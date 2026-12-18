#include "spell.h"
#include "typecheck_internal.h"
#include "parse/parse_internal.h"
#include <limits.h>

// 型検査: AST を歩いて各ノードに型を付け、演算子を dunder メソッド呼び出しへ
// 書き換える。main からコード生成の直前に呼ばれる。
// 型の道具は types.c、ジェネリクスの実体化は generics.c、ここは検査本体。

static Type* local_types[1024];
static Function* current_fn;
static Type* current_return;
// 戻り型が未確定のまま値なし return を見た印（step 136）。値なし
// return は void への確定として記録し、後続の値あり return を
// エラーにする（逆順は current_return の確定で既にエラーになる
// ため、両順序で対称になる）
static bool current_bare_return;
// 値あり return を1つでも見た印（step 140）。戻り型が型不明の
// まま確定しない値あり return（引数をそのまま返す等）がある関数を、
// 「return が無いので void」と誤って確定させないために使う
static bool current_valued_return;
// break / continue の深さ検証（step 137）: 検査中のループの
// 入れ子段数。ループ本体の検査の間だけ増やし、関数・ラムダの
// 境界では 0 に戻す（check_lambda が退避・復元する）
static int tc_loop_depth = 0;
// step 170: ラムダ捕捉の初期化前検査。検査中の関数で「ここまでに
// 必ず代入されている」ローカルスロットの集合。捕捉はラムダ作成
// 時点の値のコピーなので、まだ代入されていない変数を捕捉すると
// 未初期化の値（自分自身を代入する変数なら空のクロージャ）を
// 掴んで実行時に落ちる。代入・引数・ループ変数で印を付け、
// 分岐・ループ・短絡の右辺では合流点で絞り込む（check_node 側）。
// スロットは関数内で再利用されない（parse の locals_hw が単調）
// ため、スコープを出た変数の印が別の変数へ漏れることはない
static bool tc_assigned[1024];
// step 170: 検査中のラムダを囲む関数の積み重ね（内側が先頭）。
// ラムダ本体で未定義になった名前が、外側の関数で後から束縛される
// ローカル（相互参照・初期化前参照）かどうかを判定するために使う
static Function* tc_enclosing[64];
static int tc_enclosing_depth = 0;

static void tc_mark_assigned_offset(int offset) {
    int slot = layout_frame_slot_index(offset);
    if (slot >= 0 && slot < 1024) {
        tc_assigned[slot] = true;
    }
}

static bool* tc_assigned_snapshot(void) {
    bool* copy = malloc(sizeof(tc_assigned));
    memcpy(copy, tc_assigned, sizeof(tc_assigned));
    return copy;
}

static void tc_assigned_restore(bool* snapshot) {
    memcpy(tc_assigned, snapshot, sizeof(tc_assigned));
    free(snapshot);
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

// ND_BREAK / ND_CONTINUE の深さ（step 137）。0（未設定）は1として読む
static int exit_depth_of(Node* node) {
    return node->exit_depth > 0 ? node->exit_depth : 1;
}Function* functions;

// 本体末尾の暗黙リターンを return 文へ書き換える（定義は
// check_function_body の直前）

// プリミティブの署名表。引数と戻り値の型は呼び出しのたびに組み立てる
// （[int] は array_type で新しく作る。型の同一性は構造で判定される）
static Type* bool_type();
typedef struct {
    char* name;
    int id;         // SpellBuiltin
    int nparams;
    Type* params[2];
    Type* ret;
} BuiltinInfo;

static BuiltinInfo* find_builtin(char* name, int len) {
    static BuiltinInfo table[8];
    static bool initialized = false;
    if (!initialized) {
        // 文字列の受け渡しは [char]（1バイト/要素、step 104）
        Type* chars = array_type(&ty_char);
        Type* bool_ty = bool_type();
        table[0] = (BuiltinInfo){ "__spell_argc", BUILTIN_ARGC, 0, { NULL, NULL }, &ty_int };
        table[1] = (BuiltinInfo){ "__spell_argv_chars", BUILTIN_ARGV_CHARS, 1, { &ty_int, NULL }, chars };
        table[2] = (BuiltinInfo){ "__spell_read_file_chars", BUILTIN_READ_FILE_CHARS, 1, { chars, NULL }, chars };
        table[3] = (BuiltinInfo){ "__spell_io_ok", BUILTIN_IO_OK, 0, { NULL, NULL }, bool_ty };
        table[4] = (BuiltinInfo){ "__spell_write_file_chars", BUILTIN_WRITE_FILE_CHARS, 2, { chars, chars }, &ty_int };
        table[5] = (BuiltinInfo){ "__spell_stderr_chars", BUILTIN_STDERR_CHARS, 1, { chars, NULL }, &ty_int };
        // __spell_exit は戻らない。戻り値の型は unknown にして、文としての
        // 使用を妨げない（式の位置で使うと型は分からないものとして扱う）
        table[6] = (BuiltinInfo){ "__spell_exit", BUILTIN_EXIT, 1, { &ty_int, NULL }, &ty_unknown };
        // 標準入力の全内容を [char] で返す（step 107 の一括読み用）
        table[7] = (BuiltinInfo){ "__spell_read_stdin_chars", BUILTIN_READ_STDIN_CHARS, 0, { NULL, NULL }, chars };
        initialized = true;
    }
    for (int i = 0; i < 8; i++) {
        int nlen = (int)strlen(table[i].name);
        if (nlen == len && !memcmp(table[i].name, name, len)) {
            return &table[i];
        }
    }
    return NULL;
}

// 定義なしで呼べる外部関数の署名表（step 88）。未定義の関数呼び出しは
// 原則としてコンパイルエラーにするが、プログラムの外（libc や、リンク
// 相手の C コード）に実体がある名前は、ここに署名つきで載せたものだけ
// 通す。codegen はこれらの名前を外部シンボルとしてそのまま出す。
// 載せた根拠（prelude・suite・ドキュメントの例を全数調査した結果、
// 定義なしで呼ばれている名前はこの8件だけだった）:
//   getchar / putchar … prelude が使う libc 関数
//   fflush … テスト群（tests/*.sp）が使う libc 関数（fflush(0) の形）
//   ret3 / add / sub / add6 / sub6 … tests/funcs.c が提供する C 側の
//     テストヘルパ。test_func.sp の C ABI 連携テスト（t001〜t009）が
//     実際に呼んでいる
typedef struct {
    char* name;
    int nparams;
    Type* params[6];
    Type* ret;
} ExternInfo;

static ExternInfo* extern_table() {
    static ExternInfo table[8];
    static bool initialized = false;
    if (!initialized) {
        table[0] = (ExternInfo){ "getchar", 0, { NULL }, &ty_int };
        table[1] = (ExternInfo){ "putchar", 1, { &ty_int }, &ty_int };
        table[2] = (ExternInfo){ "fflush", 1, { &ty_int }, &ty_int };
        table[3] = (ExternInfo){ "ret3", 0, { NULL }, &ty_int };
        table[4] = (ExternInfo){ "add", 2, { &ty_int, &ty_int }, &ty_int };
        table[5] = (ExternInfo){ "sub", 2, { &ty_int, &ty_int }, &ty_int };
        table[6] = (ExternInfo){ "add6", 6, { &ty_int, &ty_int, &ty_int, &ty_int, &ty_int, &ty_int }, &ty_int };
        table[7] = (ExternInfo){ "sub6", 6, { &ty_int, &ty_int, &ty_int, &ty_int, &ty_int, &ty_int }, &ty_int };
        initialized = true;
    }
    return table;
}

static ExternInfo* find_extern(char* name, int len) {
    ExternInfo* table = extern_table();
    for (int i = 0; i < 8; i++) {
        int nlen = (int)strlen(table[i].name);
        if (nlen == len && !memcmp(table[i].name, name, len)) {
            return &table[i];
        }
    }
    return NULL;
}

// 未定義の関数呼び出しの報告（定義はファイル後方。変数の error_undef と
// 同じ基準で typo の候補を添える）
static void error_undef_func(Node* node);
static bool is_inf_type(Type* t);
static void widen_in_place(Node* e);

// 式に期待される型（双方向の型制約）。注釈つき代入の右辺・呼び出しの引数・
// 戻り値など、期待が分かる場所でだけ直前にセットし、ND_LAMBDA が消費する。
// check_node は入口でこれを取り込み、それ以外のノードでは子へ漏らさない
static Type* expected_type;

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
            for (int i = 0; i < t->func_nparams && i < 6; i++) {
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
    for (int i = 0; i < nargs && i < 6; i++) {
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
static void error_node(Node* node, char* fmt, ...) {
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
             "入力先`%.*s`は外側の変数と同名です（先に`:=`か型注釈で宣言するか、`= in` / `= in_str`で代入してください）",
             tok->len, tok->str);
}

// 本体（検査前・検査後のどちらでもよい）に値あり return があるか
// （step 170）。入れ子のラムダの中の return は数えない。戻り型が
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

// 呼び出し側から見た戻り型（step 170）。注釈・推論で確定していれば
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

// メソッドを関数値として取り出そうとした形への案内（step 170）。
// 括弧なしのメソッド参照は呼び出しなので、関数値の位置に置いても
// メソッドそのものは得られない。読み取り専用（ro self、または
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
        error_node(node, "メソッド`%.*s`を関数値として取り出すことはできません（括弧なしでも呼び出しです）。ラムダで包んでください（対象は捕捉時点のコピーで固定されます）",
            node->len, node->name);
    } else {
        error_node(node, "メソッド`%.*s`を関数値として取り出すことはできません（括弧なしでも呼び出しです）。self が ro でないメソッドは対象を変更する可能性があり、ラムダで包むと捕捉したコピーへの変更になって元の値には反映されません。直接呼んでください",
            node->len, node->name);
    }
}

// ラムダ本体の中で捕捉変数が使われている最初の位置を探す
// （step 170。初期化前捕捉のエラー位置に使う）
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
static Function* find_callable(Class* klass, char* name, int len) {
    for (Function* fn = functions; fn; fn = fn->next) {
        if (fn->klass == klass && fn->len == len && !memcmp(fn->name, name, len)) {
            return fn;
        }
    }
    return NULL;
}

// 名前と引数の個数（self を含む）が合う最初の定義。署名がプロトコルで
// 固定のメソッド（__iter__ 等）を引くときに使い、同名のオーバーロード
// の中からプロトコル形のものを優先する。個数が合うものが無ければ
// 従来の最初の一致に落とす（検証エラーは呼び出し側が出す）
static Function* find_callable_arity(Class* klass, char* name, int len, int nparams) {
    Function* first = NULL;
    for (Function* fn = functions; fn; fn = fn->next) {
        if (fn->klass == klass && fn->len == len && !memcmp(fn->name, name, len)) {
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

// ---- step 91: 同名再定義の禁止とオーバーロード解決 ----

// 関数参照の解決保留。オーバーロードされた呼び出しの引数を検査して
// いる間だけ立て、候補が複数ある名前の関数参照はその場では決めず、
// 呼び出し側が勝者を決めてから期待型で検査し直す
static bool defer_funcref;

// トークンが現在のソース（利用者のファイル）の範囲内にあるか。
// prelude 由来のトークンは別バッファを指すため、位置つきエラーに
// 使えるのは利用者のファイル内のものだけ（error_node と同じ判定）
static bool tok_in_src(Token* tok) {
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
    for (Function* fn = functions; fn; fn = fn->next) {
        if (fn->klass == klass && fn->len == len && !memcmp(fn->name, name, len)) {
            n++;
        }
    }
    return n;
}

// ---- step 170: 戻り経路検査 ----
// ブロック本体は明示 return のみで値を返す（step 140 の暗黙
// リターン廃止の実態化）。従来は末尾の式文の値が rax に残って
// そのまま戻り値として返る形があり、宣言・推論された戻り型と
// 食い違っていた。非 void の関数（注釈がある、または値あり
// return から推論される）は、全ての経路で値を返すか、戻らない
// （exit・無限ループ）ことを検査する。判定は本体検査の前に
// 元の AST で行う（for の書き換え後の形では for-else の
// 「break しなければ else」という構造が失われるため）

static bool stmt_falls_through(Node* node);
static bool seq_falls_through(Node* node) {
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
        // 値あり return が無い関数は void として確定する（step 140）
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
    for (Function* fn = functions; fn; fn = fn->next) {
        if (fn->klass != klass || fn->len != len || memcmp(fn->name, name, len)) {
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
        if (type_has_unknown(at) || type_has_unknown(pt) || !type_strict_equals(at, pt)) {
            exact = false;
        }
        // int の実引数を inf の引数へ広げる変換は、緩い一致として
        // 数える（step 112）。厳密な int 一致があればそちらが勝つ
        if (!type_equals(at, pt) && !(at->kind == TY_INT && pt && pt->kind == TY_INF)) {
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
    for (Function* fn = functions; fn; fn = fn->next) {
        if (fn->klass != klass || fn->len != len || memcmp(fn->name, name, len)) {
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
        return find_callable(klass, name, len);
    }
    ResKind rk;
    Function* fn = resolve_callable(klass, name, len, arg_types, nargs, &rk);
    if (fn) {
        return fn;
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
        for (Function* prev = functions; prev != fn; prev = prev->next) {
            if (prev->is_lambda || prev->klass != fn->klass) {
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

static Type* bool_type() {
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
        case OP_DIV: return "/";
        case OP_FDIV: return "//";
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
static Type* checked_return_type(Function* fn);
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
    // inf 型の値への int の格納は広げる（step 112）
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

static Type* check_node(Node* node);
static bool is_dict_class(Class* klass);
// クラス実体の生成値か（定義はファイル後方。step 125 の所有判定）
static bool gen_is_generation_expr(Node* e);
// 一時値として所有できる値を作る式か（定義はファイル後方。
// step 102 第3部の文の一時値ドロップと同じ判定）
static bool temp_is_producer(Node* e);
static Node* tc_slot_node(int off, Type* type, Token* tok);
static Node* tc_slot_assign(int off, Node* value, Type* type, Token* tok);
static Type* elem_value_type(Type* elem);
static Type* check_fstr(Node* node);
static Type* check_funcref(Node* node, Type* expected);
// タプル（step 157）: ネイティブな書き換え式の組み立て。本体は
// print 変換の後ろ（make_mcall / print_value_conv_expr の後）に置く
static Type* check_tuple_binop(Node* node, Type* lt, Type* rt);
static Node* tuple_str_expr(Node* recv, Type* tt, Token* tok);
static Node* tuple_hash_expr(Node* recv, Type* tt, Token* tok);
static Node* make_mcall(Node* receiver, Class* klass, Function* fn, const char* name, int len);
static Node* boolify(Node* expr, Type* t);
static void ensure_defs(Function* fn);
// 安全添え字（step 81）: 部品の組み立てと比較への横取り
static Type* build_safe_parts(Node* node, Node** guard_out, Node** value_out);
static Type* check_safe_cmp(Node* node);
// 可変引数の min / max（step 92）
static Type* check_minmax(Node* node, bool is_min, Type* expected);
static Type* check_print_multi(Node* node);
// Dict 要素へのメソッド呼び出し（step 108。定義はファイル後方）
static Type* check_mcall_dict_elem(Node* node, Type* obj, Type* outer_expected);
static void check_function_body(Function* fn);
static void check_function_body_nested(Function* fn);
static bool type_has_var(Type* t);
static bool is_assignable_place(Node* node);
static void collect_wanted(Node* n);
// str への添字代入の値セマンティクスガード（step 145）で使う部品
// （定義はファイル後方）
static int tc_temp_slot();
static Node* make_capture_assign(int offset, Node* value);
static Node* dup_place(Node* place, Node* left, Node* right);
static Node* place_via_slots_off(int base_off, Node* place);
static Node* make_copy_str_call(Node* arg, Type* str_type, Function* copy_fn);
static bool is_assignable_place(Node* node);
static bool is_str_type(Type* t);

// str への添字代入（step 145）: prelude の `__setitem__` は
// self._chars をその場で書き換えるため、受け手が共有インスタンス
// （文字列リテラル・別名経由の参照・`s[i]` の共有1文字 str など）
// だと、書き換えが共有先まで届いてしまう。書き戻し反復のガード
// （step 104）と同じ方針で、書き込む前に受け手を私物の複製へ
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
// 失われる（step 145 修正ラウンド）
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
        rebind->right_child = make_copy_str_call(via_slots ? place_via_slots_off(base_off, base) : dup_place(base, NULL, NULL), str_type, copy_fn);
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

// 値として消費される位置に void の値が来たらエラーにする
// （step 140 修正ラウンド2）。消費側の型が未確定な位置（型なし引数・
// 配列リテラルの要素など）では、型の不一致としては現れず void が
// そのまま流れ込んでしまうため、消費の境界で一律に止める。文として
// 捨てられる位置（式文としての呼び出し）だけが void を持ちうる
static void reject_void_value(Node* node, Type* t) {
    if (t && t->kind == TY_VOID) {
        // 括弧なしメソッドはメソッド値の取り出しと誤解されやすい
        // ため専用の案内にする（step 170）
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
static int check_args_expected(Node* args, Type* arg_types[6], Type* expected_list[6]) {
    int nargs = 0;
    for (Node* arg = args; arg; arg = arg->next) {
        expected_type = expected_list && nargs < 6 ? expected_list[nargs] : NULL;
        Type* at = check_node(arg);
        expected_type = NULL;
        reject_void_value(arg, at);
        if (nargs < 6) {
            arg_types[nargs] = at;
        }
        nargs++;
    }
    return nargs;
}

static int check_args(Node* args, Type* arg_types[6]) {
    return check_args_expected(args, arg_types, NULL);
}

// ---- inf 型（step 112） ----

// inf 型かどうか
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
                // （設計メモの step 112 の節に明記）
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
// 値を返す（step 112）。畳み込みの対象は ND_INFLIT と、int の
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

// 引数リストのうち、対応する引数の型が inf で実引数が int のものを
// その場で ND_WIDEN に包む（step 112）。params は引数の型の並び
// （args と位置が対応するもの。メソッドは self を除いた並び）、
// arg_types は検査済みの型の並びで、包んだ引数は inf に更新する
static void widen_args(Node* args, Type* params[], Type* arg_types[6], int nargs) {
    int i = 0;
    for (Node* a = args; a && i < nargs && i < 6; a = a->next, i++) {
        Type* pt = params ? params[i] : NULL;
        if (pt && is_inf_type(pt) && arg_types[i] && arg_types[i]->kind == TY_INT) {
            widen_in_place(a);
            arg_types[i] = &ty_inf;
        }
    }
}

// inf 型の値の文字列化（step 112）: prelude の `__inf_str` への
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

// 具体的な関数型の引数や変数へ、引数型・戻り型が不明な関数値（例: 未注釈の
// 名前付き関数を一旦変数へ入れた値や再帰で戻り型が決まらない関数）が
// 渡された場合に `type_equals` の TY_UNKNOWN 素通りを防ぐ（step 172 fix P2-2/P2-3）
static void check_callback_type(Node* loc, Type* pt, Type* at) {
    if (!pt || pt->kind != TY_FUNC || !at || at->kind != TY_FUNC
            || pt->func_nparams != at->func_nparams) {
        return;
    }
    for (int i = 0; i < pt->func_nparams && i < 6; i++) {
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
static void check_assign_type(Node* lhs, Type* expected, Type* rhs) {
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
        Node* recv = node->left_child;
        long count;
        // 乗算の AST を残し、定数添え字や期待型の検査に充填配列の規則が
        // 適用されるのを防ぐ。キャッシュ付きの3ワードのヘッダを含め、
        // 確保サイズが符号付き64ビットに収まる形に限る。
        if (!spell_emit_c && !merr && method->from_prelude && result->kind == TY_ARRAY
                && result->elem->kind == TY_INT && lt->elem->kind == TY_INT
                && recv->kind == ND_ARRAY && recv->array_len == 1
                && rt->kind == TY_INT && const_int_value(node->args, &count)
                && count >= 0
                && count <= INT64_MAX / layout_word_bytes() - 3) {
            node->array_repeat_fill = true;
        }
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
// 合わせかどうか（step 88）。unknown や型変数が絡む場合と、内側に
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
    if (node->op.binop == OP_LT || node->op.binop == OP_LE) {
        Type* at = lt->kind == TY_ARRAY ? lt : rt;
        error_node(node, "`%s`型の値に演算子`%s`は使えません", type_text(at), op_text(node->op.binop));
    }
    if (lt->kind == TY_ARRAY && rt->kind == TY_ARRAY) {
        // 配列同士は __eq__ / __ne__ へ書き換える。要素型の不一致は
        // rewrite_to_mcall の引数照合が止める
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
    // 配列は片方だけ。もう一方が判明していて配列でなければ異型
    if (eq_mismatch(lt, rt)) {
        eq_type_error(node, lt, rt);
        return bool_type();
    }
    if (lt->kind != TY_ARRAY) {
        // 左辺が配列でない（相手の型が分からないため緩く通す形）は、
        // 書き換えずに素の比較として通す。以前はここで左辺の型から
        // メソッドを探してコンパイラが落ちていた（step 88）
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

// int の被演算子を frac の構築で包む（step 150、make_copy_str_call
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

// 分数演算子 `//`（step 150）: 意味は `frac(x) / frac(y)`。被演算子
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

// 所属判定 `in` / `not in`（step 152）: `x in a` は `a.__contains__(x)`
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
    // inf 型の引数への int の値は広げる（step 112。__setitem__ の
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
    if (node->op.binop == OP_IN || node->op.binop == OP_NOTIN) {
        return check_in(node, lt, rt);
    }
    if (node->op.binop == OP_BITAND || node->op.binop == OP_BITOR
            || node->op.binop == OP_BITXOR || node->op.binop == OP_SHL
            || node->op.binop == OP_SHR) {
        // ビット演算（step 169）は int 同士だけ。bool・inf・配列・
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
            // 決まる場合は生成コードが実行時エラーにする（step 169）。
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
        // 論理演算の被演算子は真理値として解釈する（step 79）
        node->left_child = boolify(node->left_child, lt);
        node->right_child = boolify(node->right_child, rt);
        return bool_type();
    }
    if (lt->kind == TY_ADDR || rt->kind == TY_ADDR) {
        // アドレスの算術と比較（step 97）。アドレス ± int はアドレス、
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
    if (lt->kind == TY_INF || rt->kind == TY_INF) {
        // inf 型の二項演算（step 112）。相手は inf / int / 型不明 /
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
    // タプル（step 157）: 比較は要素ごとの比較の木へ書き換える。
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
            // int とクラスの混合演算（step 121）: int 側に相手の型を
            // 取るオーバーロードがあれば、そちらへ委ねる（mint99 /
            // mint17 との混合演算用）。解決は無言で試し、合うものが
            // 無ければ従来どおり下の異型エラーに落とすため、既存の
            // 診断と int 同士の解決は一切変わらない
            Type* margs[1] = { rt };
            ResKind rk;
            Function* method = resolve_callable(class_of(lt), (char*)dunder, 7, margs, 1, &rk);
            if (method) {
                return rewrite_to_mcall(node, lt, rt, dunder, 7, method);
            }
        }
        if (lt->kind == TY_ARRAY || rt->kind == TY_ARRAY) {
            return check_array_arith(node, lt, rt);
        }
        if (node->op.binop == OP_POW) {
            // int 同士の冪乗（step 105）。クラスは上の `__pow__` 経路、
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
            // 検証が済んだので専用ノードへ作り替える（step 100 の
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
            // ここで止める（step 88）
            if (eq_mismatch(lt, rt)) {
                eq_type_error(node, lt, rt);
            }
            return bool_type();
        }
        if (lt->kind == TY_INT && rt->kind == TY_CLASS) {
            // int とクラスの混合比較（step 121）: 演算と同じく、int
            // 側に相手の型を取るオーバーロードがあれば委ねる。無け
            // れば従来どおり下の相性エラーに落とす
            Type* margs[1] = { rt };
            ResKind rk;
            Function* method = resolve_callable(class_of(lt), (char*)cdunder, 6, margs, 1, &rk);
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
    // ゲートした比較へ作り替える（step 81）
    if ((node->op.binop == OP_EQ || node->op.binop == OP_NE
                || node->op.binop == OP_LT || node->op.binop == OP_LE)
            && (node->left_child->kind == ND_SAFEIDX
                || node->right_child->kind == ND_SAFEIDX)) {
        return check_safe_cmp(node);
    }
    Type* lt = check_node(node->left_child);
    // 短絡演算の右辺の代入は実行されないかもしれないため、後では
    // 初期化済みにしない（step 170）
    bool* pre = (node->op.binop == OP_AND || node->op.binop == OP_OR)
        ? tc_assigned_snapshot() : NULL;
    Type* rt = check_node(node->right_child);
    if (pre) {
        tc_assigned_restore(pre);
    }
    return check_binop_rest(node, lt, rt);
}

// 安全添え字を被演算子に持つ比較の検査（step 81）。安全添え字の側は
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

// ---- 配列の束縛コピー（step 96） ----
//
// 配列は値セマンティクス: 束縛（代入・戻り値・リテラルの要素・
// append の引数）ではディープコピーされ、使いまわし（エイリアス）の
// 概念を持たない。コピーの深さは静的な型から決める（配列の入れ子
// 段数。__rt_spell_copy_array の深さ引数は段数 - 1）。型が分からない
// 値（型不明を含む型）は深さが決められないのでコピーできない
// （現状維持。language-design.md の step 96 の節に明記）。
// クラスインスタンスは対象外で、従来どおり参照のまま

// 検査済みの式が「他と共有されない新しい配列」を生む種別かどうか。
// リテラルは評価ごとに malloc され（step 87）、[fill; n] の各スロット
// は独立（step 96 の fill 規則）。呼び出し結果は、被呼び出し側の
// 戻り値コピーと引数コピーで独立性が保証される（組み込み・外部関数
// で配列を返すものは、実行時ヘルパが毎回新しい配列を作るものだけ）
static bool expr_is_fresh(Node* expr) {
    // 番兵化の包み（step 164）は値をそのまま届ける
    if (expr->kind == ND_RANGESUM && expr->val == 3) {
        return expr_is_fresh(expr->left_child);
    }
    switch (expr->kind) {
        case ND_CONDITIONAL:
        case ND_ARRAY:
        case ND_NEWARRAY:
        case ND_FUNCALL:
        case ND_MCALL:
        case ND_VCALL:
        case ND_COPY:
        case ND_TUPLE:
        case ND_TCOPY:
        case ND_TBOX:
            return true;
        case ND_BLOCK:
            // 内包表記の書き換えブロックは新しい配列を生む
            // （step 134。通常のブロックは値を持たない）
            return expr->comp_block;
        default:
            return false;
    }
}


// ---- step 162: 小型スカラタプルのインライン化 ----
// 表現不変条件: インライン対象タプルの式は、成分ワードが連続する
// 領域（配列要素・ローカル拡張領域・一時領域・箱詰めレコード）の
// アドレスを返す。所有する箱か否かは式の形で区別する。
static bool tuple_inline_eligible(Type* t){ return type_inline_eligible(t); }
// step 162 / step 173 fix P1: 型不明の値として渡すと表現・ABI 不整合を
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
static bool expr_stable_tuple_addr(Node* e){
 return e && (e->kind==ND_TUPLE || e->kind==ND_TCOPY || e->kind==ND_TBOX
     || e->kind==ND_FUNCALL || e->kind==ND_MCALL || e->kind==ND_VCALL
     || (e->kind==ND_MEMBER && e->func));
}
static int alloc_tuple_temp(Type* t){
 // フレームオフセットは下向きに増えるため、成分0の置き場所は
 // 確保した領域の最も大きいオフセット側になる
 int off=current_fn->tc_temp_next + (t->count - 1) * layout_word_bytes();
 for(int i=0;i<t->count;i++) tc_temp_slot();
 return off;
}
static Node* make_tcopy_node(Node* expr, Type* t){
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
// 関数境界: 引数は箱詰め表現のまま（step 2 で扱う）。呼び出し側では
// 後続引数の副作用で源が動かないよう一時領域へ写し、被呼び出し側の
// プロローグが param_copy として1回だけ箱詰めする。
// step 164: 型 t の値の中に区間和キャッシュを持ちうる [int] が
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
   for(Field* f=t->klass->fields;f;f=f->next)
     if(rangesum_contains_rec(f->type,seen,nseen+1)) return true;
   return false;
  }
  case TY_ADDR:
   return rangesum_contains_rec(t->elem,seen,nseen);
  default:
   return false;
 }
}
static bool rangesum_contains(Type* t){
 Class* seen[16];
 return rangesum_contains_rec(t,seen,0);
}
// 型不明の受け側へ [int] を含む値が逃げるとき、区間和キャッシュを
// 番兵化するノードで包む（step 164）。型不明のままでは要素書き換え
// 時に無効化できないため、以後の区間和は直接計算に倒す。区間和を
// 使わないプログラムでは codegen が素通しするので生成コードは
// 変わらない
static Node* rangesum_disable_wrap(Node* expr, Type* desc, bool addr_form){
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

// 束縛地点で式を包む。型 t が配列型で、式がフレッシュでなければ
// ND_COPY で包んだノードを返し、それ以外は式をそのまま返す。
// タプル型（step 157）も値セマンティクスなので、同じ流儀で
// ND_TCOPY で包む
static Node* bind_copy(Node* expr, Type* t) {
    // step 164: 型不明の束縛先へ [int] を含む値を格納すると、以後の
    // 型不明の書き換えで区間和キャッシュを無効化できないため番兵化
    if (t && (t->kind == TY_UNKNOWN || t->kind == TY_VAR)
            && expr && expr->type && rangesum_contains(expr->type)) {
        return rangesum_disable_wrap(expr, expr->type, false);
    }
    // 束縛の受け渡し種別はレイアウト層が決める。ND_COPY / ND_TCOPY は
    // 「独立コピーが必要」という意味だけを持ち、複製の実体は格納形式
    // （現行はヒープレコード、後段では格納場所への複写）に委ねる
    if (layout_bind_transfer_kind(t, expr_is_fresh(expr), false)
            != TRANSFER_INDEPENDENT_COPY) {
        return expr;
    }
    if (t->kind == TY_TUPLE) return make_tcopy_node(expr, t);
    Node* c = create_node(ND_COPY);
    c->left_child = expr;
    c->type = t;
    c->tok = expr->tok;
    c->transfer_kind = TRANSFER_INDEPENDENT_COPY;
    return c;
}

// リテラルの要素など、連結リストの途中にあるノードをその場で包む版
static void bind_copy_in_place(Node* e, Type* t) {
    if (layout_bind_transfer_kind(t, expr_is_fresh(e), false)
            != TRANSFER_INDEPENDENT_COPY) {
        return;
    }
    Node* inner = malloc(sizeof(Node));
    *inner = *e;
    inner->next = NULL;
    Node* nxt = e->next;
    Token* tok = e->tok;
    memset(e, 0, sizeof(Node));
    e->kind = t->kind == TY_TUPLE ? ND_TCOPY : ND_COPY;
    if (e->kind == ND_TCOPY && tuple_inline_eligible(t) && current_fn) e->temp_offset = alloc_tuple_temp(t);
    e->transfer_kind = TRANSFER_INDEPENDENT_COPY;
    e->left_child = inner;
    e->type = t;
    e->tok = tok;
    e->next = nxt;
}

// ---- 配列の決定的解放 Drop（step 101） ----
//
// step 96 の値セマンティクスでは、配列の持ち主は常に1つに定まる。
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

// ---- 借用引数（step 106） ----
//
// `ro`（読み取り専用）/ `rw`（書き換え可能）の借用引数。被呼び出し側
// はプロローグのコピーをせず、呼び出し側の配列を借りる。借りた
// 引数は Drop の対象外（所有は呼び出し側）で、外へ出す場面
// （return・格納・捕捉）では通常の束縛コピーに戻る。ro を通じた
// 書き換えはコンパイルエラーにする。rw は呼び出し側のスロットの
// アドレスを引数レジスタで受け取り、要素の書き換え・成長・
// 付け替えの全てが呼び出し側へ反映される（アドレスは借用の範囲
// 内でのみ使われ、逃がす経路は作らない）

// ノードが「現在の関数の引数そのものの読み取り」なら、その引数の
// 借用種別を返す。引数でなければ BORROW_NONE
static int var_borrow_kind(Node* var) {
    if (!current_fn || !var || var->kind != ND_LVAR) {
        return BORROW_NONE;
    }
    int idx = layout_param_index(var->offset);
    if (idx < 0 || idx >= current_fn->nparams || idx >= 6) {
        return BORROW_NONE;
    }
    return current_fn->param_borrow[idx];
}

// 場所式の根を返す。添え字とフィールド（メソッド参照でないもの）と
// デリファレンスは辿り、それ以外はそのノードを返す。デリファレンスを
// 辿らないと、アドレス要素を持つ ro 配列への *a[i] = v のような書き込みが
// 「根は借用引数でない」と誤判定され、読み取り専用をすり抜ける
static Node* place_root(Node* e) {
    while (e && (e->kind == ND_INDEX
            || (e->kind == ND_MEMBER && !e->func)
            || (e->kind == ND_UNARY && e->op.unop == OP_DEREF))) {
        e = e->left_child;
    }
    return e;
}

// 場所の根が借用引数なら、その借用種別を返す
static int place_borrow_kind(Node* place) {
    return var_borrow_kind(place_root(place));
}

// 借用引数の検査で使う一時スロットを取る（step 106）。呼び出し元の
// 本体検査の開始時に current_fn->tc_temp_next が初期化されており、
// 終了時に使った分だけ stack_size が伸ばされる
static int tc_temp_slot() {
    int off = current_fn->tc_temp_next;
    current_fn->tc_temp_next = layout_next_frame_offset(current_fn->tc_temp_next);
    return off;
}

// 借用引数へ渡せる「場所」かどうか。変数・グローバル・捕捉変数・
// 添え字・フィールド・デリファレンス結果は、アドレスが取れる
static bool is_place_expr(Node* e) {
    if (!e) {
        return false;
    }
    switch (e->kind) {
    case ND_LVAR:
    case ND_GVAR:
    case ND_CAPVAR:
    case ND_INDEX:
        return true;
    case ND_MEMBER:
        return !e->func;
    case ND_UNARY:
        return e->op.unop == OP_DEREF;
    default:
        return false;
    }
}

static Capture* find_current_capture(int offset) {
    for (Capture* c = current_captures; c; c = c->next) {
        if (c->env_offset == offset) {
            return c;
        }
    }
    return NULL;
}

// ポインタや rw 引数が参照する場所では従来の箱の付け替えを維持する。
static void keep_place_tuple_box(Node* place) {
    if (place->kind == ND_GVAR) {
        LVar* var = find_global_slot(place);
        if (var) {
            var->keep_tuple_box = true;
        }
    } else if (place->kind == ND_CAPVAR) {
        Capture* c = find_current_capture(place->offset);
        if (c) {
            c->keep_tuple_box = true;
        }
    } else {
        Field* f = member_field(place);
        if (f) {
            f->keep_tuple_box = true;
        }
    }
}

// 1つの実引数（またはレシーバ）を、対応する引数の借用種別に合わせる
// （step 106）。ro 引数へはそのまま渡す（被呼び出し側がコピーを
// 省く）。rw 引数へは、場所なら borrow_addr 印付きのアドレス取りに
// 包み、場所でない式は一時スロットへ実体化して（代入＋スロットの
// アドレスのブロック式に化けさせる）借りる。実体化した値は呼び出し
// の間だけ有効で、呼び出し後は残らない（解放もしない）
static void apply_borrow_arg(Node** argp, Function* callee, int pi, Node* call) {
    (void)call;
    if (!callee || pi < 0 || pi >= 6) {
        return;
    }
    Node* arg = *argp;
    if (!arg) {
        return;
    }
    // step 164: 型不明の値を借用引数へ渡すと、被呼び出し側で構築
    // された区間和キャッシュを呼び出し側の型不明の書き換えで
    // 無効化できないため、先に番兵化する
    if (callee->param_borrow[pi] != BORROW_NONE
            && arg->type && arg->type->kind == TY_UNKNOWN
            && callee->param_types[pi]
            && rangesum_contains(callee->param_types[pi])) {
        if (callee->param_borrow[pi] == BORROW_RO) {
            *argp = rangesum_disable_wrap(arg, callee->param_types[pi], false);
            return;
        }
        if (is_place_expr(arg)) {
            *argp = rangesum_disable_wrap(arg, callee->param_types[pi], true);
            return;
        }
    }
    if (callee->param_borrow[pi] == BORROW_RO && tuple_inline_eligible(arg->type)) {
        keep_place_tuple_box(arg);
    }
    if (callee->param_borrow[pi] != BORROW_RW) {
        return;
    }
    // 読み取り専用の引数を根に持つ場所は、書き換え借用へ渡せない
    if (place_borrow_kind(arg) == BORROW_RO) {
        Node* root = place_root(arg);
        error_node(arg, "読み取り専用の引数`%.*s`は、書き換え借用引数へ渡せません", root->len, root->name);
        return;
    }
    if (is_place_expr(arg)) {
        keep_place_tuple_box(arg);
        Node* addr = create_node(ND_UNARY);
        addr->op.unop = OP_ADDR;
        addr->left_child = arg;
        addr->borrow_addr = true;
        addr->transfer_kind = TRANSFER_BORROW;
        addr->tok = arg->tok;
        addr->type = arg->type;
        // 引数リストの繋ぎを引き継ぐ
        addr->next = arg->next;
        arg->next = NULL;
        *argp = addr;
        return;
    }
    int off = tc_temp_slot();
    if (layout_frame_slot_index(off) >= 0 && layout_frame_slot_index(off) < 1024 && arg->type) {
        local_types[layout_frame_slot_index(off)] = arg->type;
    }
    Node* slot = create_node(ND_LVAR);
    slot->offset = off;
    slot->tok = arg->tok;
    slot->type = arg->type;
    Node* assign = create_node(ND_ASSIGN);
    assign->left_child = slot;
    assign->right_child = arg;
    assign->no_bind_copy = true;
    assign->tok = arg->tok;
    Node* slot_read = create_node(ND_LVAR);
    slot_read->offset = off;
    slot_read->tok = arg->tok;
    slot_read->type = arg->type;
    Node* addr = create_node(ND_UNARY);
    addr->op.unop = OP_ADDR;
    addr->left_child = slot_read;
    addr->borrow_addr = true;
    addr->transfer_kind = TRANSFER_BORROW;
    addr->tok = arg->tok;
    Node* block = create_node(ND_BLOCK);
    block->body = assign;
    assign->next = addr;
    block->type = arg->type;
    block->tok = arg->tok;
    // 引数リストの繋ぎを引き継ぐ
    block->next = arg->next;
    arg->next = NULL;
    *argp = block;
}

// 呼び出しの引数列へ借用を適用する。first は args の先頭が対応する
// 引数番号（通常呼び出しは 0、メソッド呼び出しは 1）
static void apply_borrow_args(Node* call, Function* callee, int first) {
    int i = first;
    for (Node** pp = &call->args; *pp; pp = &(*pp)->next, i++) {
        apply_borrow_arg(pp, callee, i, call);
    }
}

// 配列の入れ子の深さ引数（__rt_spell_copy_array /
// __rt_spell_free_array と同じ規約: 段数 - 1）
static int array_depth(Type* t) {
    int d = 0;
    for (; t && t->kind == TY_ARRAY; t = t->elem) {
        d++;
    }
    return d > 0 ? d - 1 : 0;
}

// 借用モード（step 98）のループ変数の記録。ループ変数のスロットは
// 反復対象の要素を借りているだけで所有しないため、終了時ドロップ・
// 付け替えドロップ・return の所有移転（コピー省略）の全てから外す。
// グローバルがループ変数の場合も同じ（付け替えドロップを付けない）
typedef struct BorrowVar BorrowVar;
struct BorrowVar {
    Function* fn;   // ローカル用。グローバルでは NULL
    int offset;     // ローカル用
    char* name;     // グローバル用
    int len;
    bool is_global;
    BorrowVar* next;
};
static BorrowVar* borrow_vars;

static void mark_borrow_local(Function* fn, int offset) {
    for (BorrowVar* b = borrow_vars; b; b = b->next) {
        if (!b->is_global && b->fn == fn && b->offset == offset) {
            return;
        }
    }
    BorrowVar* b = calloc(1, sizeof(BorrowVar));
    b->fn = fn;
    b->offset = offset;
    b->next = borrow_vars;
    borrow_vars = b;
}

static void mark_borrow_global(char* name, int len) {
    for (BorrowVar* b = borrow_vars; b; b = b->next) {
        if (b->is_global && b->len == len && !memcmp(b->name, name, len)) {
            return;
        }
    }
    BorrowVar* b = calloc(1, sizeof(BorrowVar));
    b->is_global = true;
    b->name = name;
    b->len = len;
    b->next = borrow_vars;
    borrow_vars = b;
}

static bool is_borrow_local(Function* fn, int offset) {
    for (BorrowVar* b = borrow_vars; b; b = b->next) {
        if (!b->is_global && b->fn == fn && b->offset == offset) {
            return true;
        }
    }
    return false;
}

static bool is_borrow_global(char* name, int len) {
    for (BorrowVar* b = borrow_vars; b; b = b->next) {
        if (b->is_global && b->len == len && !memcmp(b->name, name, len)) {
            return true;
        }
    }
    return false;
}

// 本体の検査終了時点で Drop の候補を fn へ控える（定義は後段。
// local_types と定義一覧が生きている間に呼ぶこと）
static void snapshot_drop_candidates(Function* fn);
static void collect_inline_locals(Function* fn);

// ---- Dict の一時キー射影（step 119） ----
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
// 対象は読み取り（__getitem__）と複合代入（step 118 の経路）。
// キーが変数・フィールド・呼び出し結果などの「新鮮でない」式の
// 場合は対象外。射影した読み取りブロックは proj_key に元の構築を
// 控えてあり、step 108 の書き戻し・矢印代入など `__getitem__`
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
                case OP_DIV: case OP_MOD: case OP_POW:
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
    for (Function* fn = functions; fn; fn = fn->next) {
        if (fn->klass != klass || fn->len != 6 || memcmp(fn->name, "__eq__", 6)) {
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
    if (typed) {
        return typed;
    }
    // 型注釈の無い候補が1つだけで、他の候補が無ければそれが解決先
    if (untyped && n_untyped == 1 && n_other == 0) {
        return untyped;
    }
    return NULL;
}

static Function* proj_find_hash(Class* klass) {
    Function* found = NULL;
    for (Function* fn = functions; fn; fn = fn->next) {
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
    for (int i = 0; i < init->nparams && i < 6; i++) {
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
// step 87 の実体化と同じく、値の束縛ではなく場所の借用として運ぶ）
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
// 引数の部分木は移動するだけで再検査しない。先頭を返し、
// tail_out に連鎖の差し込み先を返す
static Node* proj_field_assigns(Node* key, int* f_offs, Token* tok, Node*** tail_out) {
    Node* head = NULL;
    Node** tail = &head;
    int i = 0;
    for (Node* a = key->args; a; a = a->next, i++) {
        Node* as = proj_slot_assign(f_offs[i], a, &ty_int, tok);
        *tail = as;
        tail = &as->next;
    }
    *tail_out = tail;
    return head;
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
    Node** tail;
    Node* fchain = proj_field_assigns(key, f_offs, tok, &tail);
    assign_d->next = fchain;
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
            "__getitem__", 11, proj_key_node(key, f_offs, nargs, 0, tok), tok);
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
    block->body = assign_d;
    block->proj_key = key;
    Node* saved_next = node->next;
    *node = *block;
    node->next = saved_next;
    free(f_offs);
    return val_type;
}

// 射影した読み取りブロックを、通常の __getitem__ 呼び出しへ
// 組み直す（step 108 の書き戻し・矢印代入・値として先に検査された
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
    Function* get = dklass ? find_callable_arity(dklass, "__getitem__", 11, 2) : NULL;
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
    call->name = "__getitem__";
    call->len = 11;
    call->klass = dklass;
    call->func = get;
    call->left_child = dict_expr;
    call->args = key;
    call->type = block->type;
    return call;
}

// ---- Dict への複合代入の高速経路（step 118） ----
// `d[k]++` や `d[k] op= v` は、脱糖すると __getitem__ と __setitem__
// の2回の探査になる。対象が prelude の Dict で、右辺が対象の Dict に
// 触れられない単純な式のときだけ、step 108 と同じ ND_BLOCK 式へ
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

// ---- Dict getitem の read-through（step 127） ----
// `d[k]` の読み取りは値セマンティクスで配列の深いコピーを返すため、
// `d[k][i]` や `d[k].len` のような純粋な読みでも要素ごとに配列全体の
// コピーが走る。Dict の格納値は Dict 経由でしか届かず、読み取りは
// 常に深いコピーを返すため、格納実体は Dict が一意に所有し、誰も
// 別名を持たない（step 126 の不変条件）。そこで、getitem の結果を
// 直接消費する読みが次の2形だけのとき、コピーを作らず格納実体
// `d.vs[e]` から直接読む形へ融合する:
//   - `.len` 読み（値は逃げないため要素型は問わない）
//   - 単一要素読み `d[k][i]`（添え字式が干渉フリーのときだけ。
//     要素型が配列なら格納実体への別名になり値セマンティクスが
//     壊れるため従来形へ落とす）
// 融合形は step 118/126b と同じ ND_BLOCK 式:
//   { d退避; k退避; e = d.__probe_update__(k); 読み }
// __probe_update__ は __getitem__ と全く同じ探査・工場の意味論で
// 要素番号を返すため、ミス時の工場実行・挿入の時点と回数は従来と
// 一致する。キー式と辞書式の評価は退避が唯一の評価で、順序も従来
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
    Node* assign_k = tc_slot_assign(k_off, bind_copy(key_expr, key_type), key_type, tok);
    // e = d.__probe_update__(k): __getitem__ と同じ探査・工場の
    // 意味論のまま要素番号だけを得る
    Node* probe = dict_opassign_mcall(tc_slot_node(d_off, dict_type, tok),
            "__probe_update__", 16, tc_slot_node(k_off, key_type, tok), tok);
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
    assign_d->next = assign_k;
    assign_k->next = assign_e;
    assign_e->next = consumer;
    block->body = assign_d;
    if (key_type && key_type->kind == TY_ARRAY) {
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

// ---- 内包表記の集約融合（step 135） ----
// `[要素式 変数@ソース].sum()` のように内包表記が直ちに集約
// メソッド（sum / len / min / max）のレシーバになる形では、結果
// 配列を実体化せず、反復しながら蓄積する形へ書き換える。内包
// 表記は check_comprehension が ND_BLOCK（comp_block の印つき）
// へ書き換え済みなので、その内部（蓄積スロットへの append）を
// 蓄積文へ差し替え、末尾の結果読み取りを蓄積スロットの読み取り
// へ差し替える。出来上がったブロックは通常の ND_BLOCK 式として
// 消費者へ差し込む（step 118/126b/127 と同じ流儀）。
// ゲート:
//   - sum / min / max は要素型が int のときだけ。組み込みの加算と
//     比較は失敗も観測もされないため、実体化してから畳む順序と
//     完全に等価になる。クラス要素の __add__ / __lt__ はユーザー
//     コードで観測可能なため対象外（従来形に落とす）
//   - len は要素型を問わない。要素式は全て評価してから捨てる形
//     を保つ（副作用・エラーが消えない）
//   - 空のとき: len は 0。sum も 0（step 139 で実体化版と一緒に
//     変更。蓄積スロットの初期値 0 がそのまま答えになる）。min /
//     max は実体化版（prelude の Array.min / max が先頭要素
//     self[0] を読む）が範囲外エラーで終わるため、融合形も同じ
//     実行時エラーで終わるよう、蓄積が一度も起きなかった場合は
//     長さ0の配列への添え字で同じエラーを踏ませる
// ソースのスナップショット意味論・要素の評価順は内包表記の
// 書き換えそのまま（イテレータ取得とループは無変更）。
// 環境変数 SPELL_DISABLE_COMP_FUSION で融合を止められる

static bool comp_fusion_disabled(void) {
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
    //   body = [結果初期化, イテレータ取得, while, 結果読み取り]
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
        // sum は step 139 で空でも 0 を返すため回数が要らない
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
    // 初期値の 0 が答えになる。step 139）。min / max は空チェック
    // （実体化版の self[0] と同じ範囲外エラーを踏む）の後に蓄積値
    // の読み取り
    Node* acc_read = tc_slot_node(acc_off, &ty_int, tok);
    if (op == COMP_OP_LEN || op == COMP_OP_SUM) {
        loop->next = acc_read;
    } else {
        Node* empty_arr = create_node(ND_ARRAY);
        empty_arr->array_len = 0;
        empty_arr->type = array_type(&ty_int);
        empty_arr->tok = tok;
        Node* idx = create_node(ND_INDEX);
        idx->left_child = empty_arr;
        idx->right_child = comp_fusion_num(0, tok);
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

    // 消費者へ差し込む（step 127 と同じ流儀）
    Node* saved_next = consumer->next;
    *consumer = *block;
    consumer->next = saved_next;
    return &ty_int;
}

// メソッド呼び出し形の融合判定。node はレシーバ検査済みの
// ND_MCALL、block はそのレシーバ（内包ブロック）、obj はその型。
// 適用できなければ NULL
static Type* comp_fusion_try_mcall(Node* node, Node* block, Type* obj) {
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

// 空の sum は 0（step 139）: [int] / [inf] 配列への `.sum()` 呼び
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
// まま。これが step 139 の決定範囲）。
// 包んだ内側の呼び出しは検査済みの元ノードそのもので、レシーバ
// だけ一時スロットの読み取りへ差し替える（step 108 の一時変数
// 経由と同じ形）。レシーバの評価は1回だけ。レシーバがフレッシュ
// な生成子のときは、その所有が一時スロットへ移るため、ブロック
// の scope_drops へ解放を登録する（step 134 のイテレータと同じ
// 方式。借り物のレシーバは登録しない）。
// SPELL_DISABLE_COMP_FUSION で step 135 の融合と一緒に止まる
// （止めた場合は prelude の従来挙動に完全に戻る）
static Type* sum_zero_wrap(Node* node, Type* obj) {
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
    if (!spell_emit_c && elem->kind == TY_INT && node->func->nparams == 1
            && node->func->klass && node->func->klass->origin
            && node->func->klass->type->kind == TY_ARRAY
            && node->func->klass->type->elem->kind == TY_INT) {
        // step 221: 専用走査は空配列にも対応する。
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

// 高速経路の本体。適用できなければ NULL を返す（呼び出し側は従来の
// 検査を続ける）。node は脱糖済みの ND_ASSIGN で、step 87 の実体化が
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
    // __getitem__ の結果なら従来形に任せる（step 108 の領分）。
    // step 119 の射影ブロックも同じ理由で対象外
    if (dict_expr->kind == ND_MCALL && dict_expr->len == 11
            && !memcmp(dict_expr->name, "__getitem__", 11)) {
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
    // 一時キーの射影（step 119）: キーがその場で作られる新鮮な構築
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
            Node** ftail;
            Node* fchain = proj_field_assigns(key, f_offs, tok, &ftail);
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
            base_assign->next = fchain;
            *ftail = e_assign;
            e_assign->next = ifn;
            ifn->next = r_assign;
            r_assign->next = store;
            store->next = result;
            Node* block = create_node(ND_BLOCK);
            block->tok = tok;
            block->type = val_type;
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
    // と同じ）。dict と key は step 87 の退避スロット読みで渡す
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
    // ブロックを組み立て、node 自身を置き換える（step 108 と同じ作法。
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
    block->body = base_assign;
    Node* saved_next = node->next;
    *node = *block;
    node->next = saved_next;
    return val_type;
}

// ---- 複合代入の格納先の再解決 ----
// step 87 の退避形は対象の基底ポインタを右辺評価の前に退避するが、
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
        // 対象コンテナの退避は場所の借用で、値の束縛ではない（step 87）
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
                Class* pk = gi->klass
                    ? (gi->klass->origin ? gi->klass->origin : gi->klass) : NULL;
                bool is_pos = pk && pk->len == 4
                    && (!memcmp(pk->name, "Pos2", 4) || !memcmp(pk->name, "Pos3", 4));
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
            if (!e->func || e->len != 11 || memcmp(e->name, "__getitem__", 11)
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

static Type* check_assign(Node* node) {
    // 借用引数（step 106）: 読み取り専用の引数を根に持つ場所への
    // 代入は、要素への代入・付け替えとも禁止する。右辺の検査より
    // 先に判定する（安全添え字と同じ理由）
    if (place_borrow_kind(node->left_child) == BORROW_RO) {
        Node* root = place_root(node->left_child);
        error_node(node, "読み取り専用の引数`%.*s`は書き換えられません", root->len, root->name);
    }
    // 安全添え字は読み取り専用（step 81）。複合代入・入力対象・
    // 複数代入の対象も、脱糖や check_multiassign 経由でここへ来る。
    // 右辺の検査より先に判定する（複合代入では対象ノードが右辺と
    // 共有されており、先に検査すると書き換えられてしまうため）
    if (node->left_child->kind == ND_SAFEIDX) {
        error_node(node->left_child, "安全添え字には代入できません");
    }
    // スライスは読み取り専用（step 85）。安全添え字と同じく、
    // 右辺の検査より先に判定する
    if (node->left_child->kind == ND_SLICE) {
        error_node(node->left_child, "スライスには代入できません");
    }
    // INF はリテラル（step 112）。true / false と同じく代入できない
    if (node->left_child->kind == ND_INFLIT) {
        error_node(node->left_child, "`INF`には代入できません");
    }
    // タプルの要素は不変（step 157）。複合代入では対象ノードが
    // 右辺の読みと共有され、先に読みが検査されると ND_TINDEX へ
    // 作り替わっているため、そちらの形もここで先に弾く
    if (node->left_child->kind == ND_TINDEX) {
        error_node(node->left_child, "タプルの要素は書き換えられません");
    }
    // 複合代入と ++/-- は脱糖で対象ノードが代入先と二項演算の被演算子に
    // 共有される（右辺の左の子と代入先が同一ノード）。対象が添え字・
    // フィールドだと、オブジェクト式と添え字が読み書きで2回評価され、
    // 副作用があると読み書きの対象がずれる（step 87）。そこで対象の
    // 動的な部分を一時スロットへ1回だけ評価する代入に置き換え、読み
    // 取り側はスロット読みで組み直す。スロットは parse 時に
    // ND_OPASSIGN が node->offset から2つ確保してある
    Node* opassign_lhs0 = NULL;
    Node* opassign_read = NULL;
    {
        Node* lhs0 = node->left_child;
        // タプルの要素への複合代入（step 157）: 要素は不変なので、
        // 巻き上げ（添え字を退避スロット読みへ作り替える処理）へ
        // 進む前に弾く。作り替えた後の読みは定数添え字でなくなる
        // ため、ここで判定しないと別のエラーメッセージになる
        if (lhs0->kind == ND_INDEX && node->right_child->kind == ND_BINOP
                && node->right_child->left_child == lhs0) {
            Node* base = lhs0->left_child;
            Type* bt = NULL;
            if (base->kind == ND_LVAR) {
                bt = local_types[layout_frame_slot_index(base->offset)];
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
            // コピーすると書き込みが複製側へ行ってしまう（step 96）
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
    // Dict への複合代入の高速経路（step 118）。実体化済みの添え字
    // 対象にだけ効く。適用できなければ従来の検査を続ける
    if (opassign_lhs0 && opassign_lhs0->kind == ND_INDEX) {
        Type* fast = try_check_dict_opassign(node, opassign_lhs0);
        if (fast) {
            return fast;
        }
    }
    // 右辺への期待型: 注釈があれば注釈、なければ代入先の記録済みの型
    if (node->anno) {
        expected_type = node->anno;
    } else if (node->left_child->kind == ND_LVAR) {
        expected_type = local_types[layout_frame_slot_index(node->left_child->offset)];
    } else if (node->left_child->kind == ND_GVAR) {
        Type* gt = find_global_type(node->left_child);
        expected_type = gt->kind != TY_UNKNOWN ? gt : NULL;
    }
    Type* rhs = check_node(node->right_child);
    expected_type = NULL;
    // 値を返さない呼び出しの結果は代入できない（step 140）。
    // 括弧なしメソッド（step 170）はメソッド値の取り出しと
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
            && opassign_read->type && opassign_read->type->kind == TY_ARRAY) {
        Node* copy = create_node(ND_COPY);
        copy->transfer_kind = TRANSFER_INDEPENDENT_COPY;
        copy->left_child = opassign_read;
        copy->type = opassign_read->type;
        copy->tok = opassign_read->tok;
        node->right_child->left_child = copy;
    }
    Node* lhs = node->left_child;
    // inf 型への代入（step 112）: 対象の型が inf で右辺が int なら、
    // 広げる変換で包む。対象の型は注釈・記録済みの型から引く
    // （添え字と捕捉変数は各分岐の中で扱う）
    {
        Type* target_hint = node->anno;
        if (!target_hint && lhs->kind == ND_LVAR) {
            target_hint = local_types[layout_frame_slot_index(lhs->offset)];
        } else if (!target_hint && lhs->kind == ND_GVAR) {
            Type* gt = find_global_type(lhs);
            target_hint = gt->kind != TY_UNKNOWN ? gt : NULL;
        }
        if (is_inf_type(target_hint) && rhs->kind == TY_INT) {
            node->right_child = widen_to_inf(node->right_child);
            rhs = &ty_inf;
        }
    }
    // 一時キー射影（step 119）で作った読み取りブロックが代入先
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
        Type* recorded = local_types[layout_frame_slot_index(lhs->offset)];
        check_assign_type(lhs, node->anno, rhs);
        check_assign_type(lhs, recorded, rhs);
        if (!recorded && (node->anno || rhs->kind != TY_UNKNOWN)) {
            local_types[layout_frame_slot_index(lhs->offset)] = node->anno ? node->anno : rhs;
        }
        lhs->type = local_types[layout_frame_slot_index(lhs->offset)];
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
        Type* bt = check_node(lhs->left_child);
        if (bt->kind == TY_TUPLE) {
            // タプルの要素は不変（step 157）
            error_node(node, "タプルの要素は書き換えられません");
        }
        if (bt->kind == TY_CLASS) {
            Type* it = check_node(lhs->right_child);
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
                // str への通常代入は値セマンティクスガード経由
                // （step 145）。複合代入は巻き上げ済みの形でここへ
                // 来る（node は ND_OPASSIGN）が、str の複合代入は
                // 連結・繰り返しの先頭文字を変えられないため、
                // 従来の書き換えのままで観測可能な差は無い
                rewrite_str_setitem(node, class_of(bt), lhs->left_child, lhs->right_child, it, rhs, node->right_child, bt);
            } else {
                rewrite_to_setitem(node, class_of(bt), lhs->left_child, lhs->right_child, it, rhs, node->right_child);
            }
        } else {
            // 格納対象としての検査では read-through を融合しない
            // （step 127。格納先は一時コピーのまま保つ）
            tc_read_fusion_suppress++;
            Type* elem = check_node(lhs);
            tc_read_fusion_suppress--;
            // inf 型の要素への int の代入は広げる（step 112）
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
        // inf 型の捕捉変数への int の代入は広げる（step 112）
        if (is_inf_type(cap_type) && rhs->kind == TY_INT) {
            node->right_child = widen_to_inf(node->right_child);
            rhs = &ty_inf;
        }
        if (cap_type->kind != TY_UNKNOWN && rhs->kind != TY_UNKNOWN && !type_equals(cap_type, rhs)) {
            error_node(lhs, "変数`%.*s`の型は`%s`ですが、`%s`が代入されています%s", lhs->len, lhs->name, type_text(cap_type), type_text(rhs), defaulted_lambda_suffix_pair(cap_type, rhs));
        }
        lhs->type = cap_type;
    } else {
        // 格納対象としての検査では read-through を融合しない
        // （step 127。`d[k].len` への代入エラーも従来どおり
        // ND_LEN の判定で出す）
        tc_read_fusion_suppress++;
        check_node(lhs);
        tc_read_fusion_suppress--;
        if (lhs->kind == ND_LEN) {
            error_node(lhs, "`len`には代入できません");
        }
        if (lhs->kind == ND_MEMBER && lhs->func) {
            error_node(lhs, "メソッド`%.*s`には代入できません", lhs->len, lhs->name);
        }
        if (lhs->kind == ND_FUNCREF) {
            error_node(lhs, "関数`%.*s`には代入できません", lhs->len, lhs->name);
        }
        if (lhs->kind == ND_MCALL || lhs->kind == ND_FUNCALL || lhs->kind == ND_VCALL) {
            error_node(lhs, "呼び出しの結果には代入できません");
        }
        if (lhs->kind == ND_LAMBDA) {
            error_node(lhs, "ラムダには代入できません");
        }
        if (lhs->kind == ND_BOOL) {
            error_node(lhs, "`%.*s`には代入できません", lhs->len, lhs->name);
        }
    }
    // 入力修飾子 `-`（step 131）の読み取り代入は、対象の型が int の
    // ときだけ許す。型が分かっていて int でない場合はここで弾く
    // （対象が inf だと、上の広げ込みで読み取り代入が素通りし、
    // 展開先の `-= 1` も inf の演算として通ってしまうため）
    if (node->input_minus && lhs->type && lhs->type->kind != TY_INT
            && lhs->type->kind != TY_UNKNOWN) {
        error_node(lhs, "入力修飾子`-`は`int`の対象にだけ付けられますが、`%.*s`の型は`%s`です",
                lhs->len, lhs->name, type_text(lhs->type));
    }
    // 束縛コピー（step 96）: 配列型の右辺は、束縛先と独立な複製を
    // 格納する。__setitem__ への書き換え（上の早期 return と、添え字
    // 分岐で node 自体が ND_MCALL に書き換わった場合）は対象外で、
    // 格納は被呼び出し側の引数コピーに任せる。内部の退避代入
    // （no_bind_copy）も対象外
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
        // Drop（step 101）: 本物の束縛である印。後段解析はこの印の
        // ある代入だけに付け替えドロップを付ける
        node->bind_real = true;
        node->transfer_kind = layout_bind_transfer_kind(rhs,
            expr_is_fresh(node->right_child), false);
        node->right_child = bind_copy(node->right_child, rhs);
    }
    // 初期化前捕捉の検査（step 170）: 右辺の検査が終わって初めて
    // 代入先は初期化済みになる。右辺のラムダが代入先自身を捕捉
    // する形は、ここへ来る前に check_lambda で止まる
    tc_mark_assigned_target(lhs);
    return rhs;
}

// prelude の Deque かどうか（実体化済みなら origin で判定する）。
// 要素型の既定 int と引数なし構築は、埋め草のファクトリが意味論を
// 持たないこのクラスだけの特例（step 76）
static bool is_deque(Class* klass) {
    Class* o = klass->origin ? klass->origin : klass;
    return (o->len == 5 && !memcmp(o->name, "Deque", 5));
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
    } else if (elem->kind == TY_CLASS && elem->klass) {
        Class* o = elem->klass->origin ? elem->klass->origin : elem->klass;
        if (o->len == 4 && !memcmp(o->name, "bool", 4)) {
            name = "zero_bool";
        } else if (o->len == 3 && !memcmp(o->name, "str", 3)) {
            name = "zero_str";
        } else if (o->len == 4 && !memcmp(o->name, "Pos2", 4)) {
            name = "zero_pos2";
        } else if (o->len == 4 && !memcmp(o->name, "Pos3", 4)) {
            name = "zero_pos3";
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

// 型のゼロ値を作る式を合成する（step 77 の型を引数に渡す構築用）。
// 配列・文字列のリテラルノードは合成しない: 文字列は prelude の
// zero_str 呼び出し、配列は zero_array 呼び出し（どちらも prelude 側で
// 通常に解析されたリテラルを返す）で代用し、クラスは __init__ の
// 引数を再帰的にゼロで埋めた構築にする。型検査の段階で配列リテラルを
// 合成すると、置き場所（offset）が割り当てられず壊れるため
// （step 76 の知見）。数値・真理値の葉ノードは置き場所を必要とせず、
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
            // inf 型のゼロ値は有限の 0（step 112）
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
            // タプル（step 157）は要素を再帰的にゼロ化したリテラル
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
            for (int i = 1; i < init->nparams && i < 6; i++) {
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
static Node* make_zero_value_factory(Node* node, Type* elem) {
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
    Node* lam = create_node(ND_LAMBDA);
    lam->func = fn;
    lam->name = name;
    lam->len = fn->len;
    lam->tok = node->tok;
    return lam;
}

static Type* check_construct(Node* node, Class* klass, Type* arg_types[6], int nargs, Type* expected_ty) {
    if (klass->type->kind != TY_CLASS) {
        error_node(node, "`%.*s`はクラスではありません", klass->len, klass->name);
    }
    if (klass->tparam_count > 0) {
        // __init__ がオーバーロードされている場合は、引数の個数が合う
        // ものを推論に使う（step 91）。合うものが無ければ最初の定義
        Function* ginit = NULL;
        for (Function* fn = functions; fn; fn = fn->next) {
            if (fn->klass == klass && fn->len == 8 && !memcmp(fn->name, "__init__", 8)) {
                if (!ginit) {
                    ginit = fn;
                }
                if (fn->nparams - 1 == nargs) {
                    ginit = fn;
                    break;
                }
            }
        }
        Type* gtargs[MAX_TPARAMS] = {};
        if (ginit) {
            for (int i = 0; i < nargs && i + 1 < ginit->nparams; i++) {
                unify_type(ginit->param_types[i + 1], arg_types[i], klass, gtargs);
            }
        }
        // 構築時の明示的な型引数（step 76）は、引数からの推論より優先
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
                        if (!type_equals(expected_ty->targs[i], node->ctor_targs[i])) {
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
        // Deque は、それでも決まらない要素型の既定を int とする
        // （step 76）。Dict のファクトリは無いキーの初期値として観測
        // できる意味論を持つため、一般のジェネリッククラスには広げない
        if (is_deque(klass)) {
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
    // 引数なしの Deque と型渡しの Deque(T) は、要素型のゼロ値で
    // ファクトリを補う。合成した引数も通常の引数照合にかける
    if (nargs == 0 && init && init->nparams == 2 && klass->targ_count == 1 && is_deque(klass)) {
        Type* elem = klass->targs[0];
        Node* factory = make_zero_value_factory(node, elem);
        if (!factory) {
            if (node->ctor_type_arg) {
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
    // されたファクトリを含む）で選び直す（step 91）。個数が合うものが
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
    int expected = init ? init->nparams - 1 : 0;
    if (nargs != expected) {
        error_node(node, "クラス`%.*s`の`__init__`の引数は%d個ですが、%d個が指定されています", klass->len, klass->name, expected, nargs);
    }
    // 個数が合わない場合（キャプチャ有効時にだけここへ到達する）は、
    // 対応する引数がある分だけ照合する（param_types の範囲外を読まない）
    for (int i = 0; init && i < nargs && i + 1 < init->nparams; i++) {
        Type* pt = init->param_types[i + 1];
        if (pt && arg_types[i]->kind != TY_UNKNOWN && !type_equals(pt, arg_types[i])) {
            error_node(node, "クラス`%.*s`の`__init__`の引数には`%s`が必要ですが、`%s`が指定されています%s", klass->len, klass->name, type_text(pt), type_text(arg_types[i]), defaulted_lambda_suffix(arg_types[i]));
        }
    }
    // 借用引数（step 106）: __init__ の引数への rw の適用
    if (init) {
        prepare_boundary_args(node, init, 1);
        apply_borrow_args(node, init, 1);
    }
    return klass->type;
}

// 期待される関数型が具体的な引数型を要求しているのに、参照先の
// 名前付き関数の引数に型注釈が無い場合は誤解釈を防ぐため案内エラーにする
// （step 172 fix P2-3）
static bool check_funcref_unannotated_params(Node* node, Function* fn, Type* expected) {
    if (!expected || expected->kind != TY_FUNC || fn->nparams != expected->func_nparams) {
        return false;
    }
    for (int i = 0; i < fn->nparams && i < 6; i++) {
        Type* et = expected->func_params[i];
        Type* fp = fn_param(fn, i);
        if (et && et->kind != TY_UNKNOWN && !type_has_var(et) && fp->kind == TY_UNKNOWN) {
            error_node(node, "関数`%.*s`の引数%dには型注釈が必要です（`%s`の型注釈を付けるか、ラムダを使ってください）",
                fn->len, fn->name, i + 1, type_text(et));
            return true;
        }
    }
    return false;
}

// 前方参照でも関数値と比較演算子で同じ戻り型を使う。
static Type* checked_return_type(Function* fn) {
    Type* ret = effective_return_type(fn);
    if (ret->kind == TY_UNKNOWN && !fn->tc_done) {
        check_function_body_nested(fn);
        ret = effective_return_type(fn);
    }
    return ret;
}

// 関数参照の解決先を記録し、その関数型を返す
static Type* funcref_type(Node* node, Function* fn) {
    node->func = fn;
    node->funcref_deferred = false;
    // 書き換え借用引数は呼び出し規約が違う（スロットのアドレスを
    // 渡す）ため、借用を表せない関数型の値にはできない（step 106）。
    // 読み取り専用だけなら規約は通常と同じなので許す
    for (int i = 0; i < fn->nparams && i < 6; i++) {
        if (fn->param_borrow[i] == BORROW_RW) {
            error_node(node, "書き換え借用引数を持つ関数`%.*s`は関数値として使えません", fn->len, fn->name);
            break;
        }
    }
    Type* ret = checked_return_type(fn);
    Type* params[6];
    for (int i = 0; i < fn->nparams && i < 6; i++) {
        params[i] = fn_param(fn, i);
    }
    return func_type(params, fn->nparams, ret);
}

// 関数参照: 関数のシグネチャから関数型を組み立てる。同名の定義が
// 複数ある場合（step 91）は、期待される関数型（注釈など）の引数型列と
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
        if (check_funcref_unannotated_params(node, fn, expected)) {
            return &ty_unknown;
        }
        return funcref_type(node, fn);
    }
    if (expected && expected->kind == TY_FUNC) {
        Function* found = NULL;
        int nfound = 0;
        for (Function* fn = functions; fn; fn = fn->next) {
            if (fn->klass || fn->len != node->len || memcmp(fn->name, node->name, node->len)) {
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
            return funcref_type(node, found);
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

// step 171: 数値文脈だけの int 既定のための使用位置解析。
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
    return op == OP_BITNOT || op == OP_NOT;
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
// 検査状態（local_types と現在関数まわり）を退避してから本体を歩く。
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
    // ため、書き換え借用引数は付けられない（step 106）
    for (int i = 0; i < fn->nparams && i < 6; i++) {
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
                // 型変数の期待型は unknown として受ける（step 168）。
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
        // 「戻り値は T ですが int」と誤って弾かれる（step 168:
        // SegTree へプレースホルダラムダを直接渡す形）
        if (!fn->return_type && expected->func_ret && expected->func_ret->kind != TY_UNKNOWN
                && !type_has_var(expected->func_ret)) {
            fn->return_type = expected->func_ret;
        }
    }
    for (int i = 0; i < fn->nparams; i++) {
        if (!fn->param_types[i]) {
            // step 171: 数値文脈だけの int 既定。期待型も注釈もなく、
            // 借用印のない引数について、使用が算術・ビット演算・
            // 数値比較・論理演算の範囲に収まる場合だけ int とみなす
            ParamUseInfo uinfo = {};
            if (fn->param_borrow[i] == BORROW_NONE) {
                ParamRefTarget tgt = { false, layout_param_offset(i), NULL };
                walk_param_use(fn->body, tgt, &uinfo);
            }
            if (uinfo.saw_numeric && !uinfo.saw_disallowed) {
                fn->param_types[i] = &ty_int;
                fn->param_int_defaulted |= (unsigned char)(1u << i);
            } else if (uinfo.saw_index_member_method) {
                error_node(node, "ラムダの引数の型が分かりません（添字アクセス・フィールドアクセス・メソッド呼び出しがある引数は int と既定されません。型注釈を付けるか、関数型が期待される場所で使ってください）");
            } else {
                error_node(node, "ラムダの引数の型が分かりません（数値演算・ビット演算・比較・論理演算のみに使う引数だけ int と既定されます。型注釈を付けるか、関数型が期待される場所で使ってください）");
            }
        }
    }
    // 捕捉の型を確定する。直接捕捉は外側の local_types から、推移的捕捉は
    // 捕まえ元の捕捉（外側ラムダの検査で確定済み）から取る
    for (Capture* c = fn->captures; c; c = c->next) {
        if (c->src_is_env) {
            c->type = c->src_cap && c->src_cap->type ? c->src_cap->type : &ty_unknown;
        } else {
            Type* t = local_types[layout_frame_slot_index(c->src_offset)];
            c->type = t ? t : &ty_unknown;
            // 初期化前捕捉（step 170）: 捕捉は作成時点の値のコピー
            // なので、自分自身を代入する変数や、まだ代入されて
            // いない変数を捕捉しても後からの代入は見えず、未初期化
            // の値を掴む。自己再帰はローカル def へ誘導する。
            // トップレベルのグローバルは捕捉されず呼び出し時点で
            // 読まれるため、この検査の対象ではない
            int slot = layout_frame_slot_index(c->src_offset);
            if (slot >= 0 && slot < 1024 && !tc_assigned[slot]) {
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
    // 戻り経路は検査前の元の AST で判定する（step 170）
    bool body_falls = seq_falls_through(fn->body);
    Node* tail_expr = tail_expr_candidate(fn->body);
    Type* saved_types[1024];
    memcpy(saved_types, local_types, sizeof(local_types));
    bool saved_assigned[1024];
    memcpy(saved_assigned, tc_assigned, sizeof(tc_assigned));
    Function* saved_fn = current_fn;
    Type* saved_return = current_return;
    bool saved_bare_return = current_bare_return;
    bool saved_valued_return = current_valued_return;
    Capture* saved_captures = current_captures;
    // ループの入れ子は関数の境界でリセットされる（step 137）:
    // ラムダの中の break / continue は外側のループに結びつかない
    int saved_loop_depth = tc_loop_depth;
    tc_loop_depth = 0;
    // ラムダ本体は独立した解決の範囲。本体の中の関数参照は、外側の
    // オーバーロード呼び出しの保留（勝者の期待型での再検査）の対象に
    // ならないため、保留はここで落とす（step 91）
    bool saved_defer = defer_funcref;
    defer_funcref = false;
    memset(local_types, 0, sizeof(local_types));
    memset(tc_assigned, 0, sizeof(tc_assigned));
    ensure_defs(fn);
    if (saved_fn && tc_enclosing_depth < 64) {
        tc_enclosing[tc_enclosing_depth++] = saved_fn;
    }
    current_fn = fn;
    current_return = fn->return_type;
    current_bare_return = false;
    current_valued_return = false;
    current_captures = fn->captures;
    // 借用引数の実体化用の一時スロット（step 106）
    fn->tc_temp_next = layout_next_frame_offset(fn->stack_size);
    for (int i = 0; i < fn->nparams && i < 6; i++) {
        tc_assigned[i + 1] = true;
        if (fn->param_types[i]) {
            local_types[i + 1] = fn->param_types[i];
        }
    }
    if (fn->local_def_self_offset) {
        Type* ret = effective_return_type(fn);
        if (ret->kind == TY_UNKNOWN) {
            error_node(node, "値を返す再帰ローカル def には戻り値の型注釈が必要です（例: `-> int`）");
        }
        Type* params[6];
        for (int i = 0; i < fn->nparams; i++) {
            params[i] = fn->param_types[i] ? fn->param_types[i] : &ty_unknown;
        }
        int slot = layout_frame_slot_index(fn->local_def_self_offset);
        local_types[slot] = func_type(params, fn->nparams, ret);
        tc_assigned[slot] = true;
    }
    if (fn->lambda_expr_body && fn->body && fn->body->kind == ND_RETURN
            && fn->body->left_child && !fn->body->next) {
        // step 171: `=> 式` とプレースホルダラムダの式本体。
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
            // 暗黙リターンは廃止（step 140）: 末尾の式文はただの文として
            // 評価され、戻り値にはならない
            check_node(*link);
        }
    }
    collect_inline_locals(fn);
    if (fn->tc_temp_next > layout_next_frame_offset(fn->stack_size)) {
        int max_off = fn->tc_temp_next - layout_word_bytes();
        fn->stack_size = layout_align_frame_bytes(max_off);
    }
    // 戻り経路検査（step 170）: 非 void のラムダは全経路で返すこと
    check_return_path(fn, body_falls, tail_expr, current_valued_return,
        node->tok);
    // 明示 return で戻り型が決まらなかったラムダは void（step 140）。
    // 型不明の値あり return がある場合は従来どおり未確定のまま
    if (!fn->return_type && !current_valued_return) {
        fn->return_type = &ty_void;
    }
    snapshot_drop_candidates(fn);
    defer_funcref = saved_defer;
    fn->lambda_checked = true;
    Type* params[6];
    for (int i = 0; i < fn->nparams && i < 6; i++) {
        params[i] = fn->param_types[i] ? fn->param_types[i] : &ty_unknown;
    }
    fn->func_type = func_type(params, fn->nparams, fn->return_type ? fn->return_type : &ty_unknown);
    fn->func_type->func_param_defaulted = fn->param_int_defaulted;
    memcpy(local_types, saved_types, sizeof(local_types));
    memcpy(tc_assigned, saved_assigned, sizeof(tc_assigned));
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
    Type* expected_list[6] = {};
    if (lt->kind == TY_FUNC) {
        for (int i = 0; i < lt->func_nparams && i < 6; i++) {
            expected_list[i] = lt->func_params[i];
        }
    }
    Type* arg_types[6];
    // 関数値の呼び出しはシグネチャが1つに定まっているため、その引数に
    // 現れる関数参照は保留せず、その場の期待型で解決する（step 91）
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
    for (int i = 0; i < nargs && i < lt->func_nparams && i < 6; i++) {
        Type* pt = lt->func_params[i];
        if (pt && arg_types[i]->kind != TY_UNKNOWN && !type_equals(pt, arg_types[i])) {
            if (lt->func_param_defaulted & (1u << i)) {
                error_node(node, "関数値の引数には`%s`が必要ですが、`%s`が指定されています（ラムダの引数は数値文脈のため int と既定しました。別の型で使う場合は型注釈を付けてください）", type_text(pt), type_text(arg_types[i]));
            } else {
                error_node(node, "関数値の引数には`%s`が必要ですが、`%s`が指定されています%s", type_text(pt), type_text(arg_types[i]), defaulted_lambda_suffix(arg_types[i]));
            }
        }
    }
    { int i = 0; for (Node** pp = &node->args; *pp; pp = &(*pp)->next, i++) { if (i < lt->func_nparams) { Node* nxt = (*pp)->next; *pp = prepare_boundary_arg(*pp, lt->func_params[i]); (*pp)->next = nxt; } } }
    return lt->func_ret ? lt->func_ret : &ty_unknown;
}

// 保留したまま残っている関数参照を探す（step 91）。直接の引数として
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
// と解決（step 91）。勝者を返し、arg_types と *nargs_out を埋める。
// 勝者が決まらなければ node の位置でエラーを出して NULL を返す
static Function* resolve_overloaded_call(Node* node, Class* klass, char* name, int len,
                                         Type* arg_types[6], int* nargs_out) {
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
    for (Function* fn = functions; fn; fn = fn->next) {
        if (fn->klass == klass && fn->len == len && !memcmp(fn->name, name, len)
                && fn->nparams - off == nargs) {
            arity_n++;
            arity_fn = fn;
        }
    }
    if (arity_n == 0) {
        // 引数は検査だけしておき（後続の診断のため）、個数の合う候補が
        // 無いことを、定義されている個数つきで伝える
        Type* dummy[6];
        check_args_expected(node->args, dummy, NULL);
        char arities[256];
        arities[0] = '\0';
        size_t used = 0;
        bool first = true;
        for (Function* fn = functions; fn; fn = fn->next) {
            if (fn->klass != klass || fn->len != len || memcmp(fn->name, name, len)) {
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
        Type* expected_list[6] = {};
        for (int i = 0; i < arity_fn->nparams - off && i < 6; i++) {
            expected_list[i] = arity_fn->param_types[off + i];
        }
        check_args_expected(node->args, arg_types, expected_list);
        return arity_fn;
    }
    // 複数候補: 全候補で厳密に一致する引数だけを期待型にして検査する。
    // 候補ごとに違う引数（ラムダ・関数参照）は期待型なしで検査し、
    // 関数参照の解決は保留する
    Type* expected_list[6] = {};
    for (int i = 0; i < nargs && i < 6; i++) {
        Type* common = NULL;
        bool all_same = true;
        for (Function* fn = functions; fn; fn = fn->next) {
            if (fn->klass != klass || fn->len != len || memcmp(fn->name, name, len)
                    || fn->nparams - off != nargs) {
                continue;
            }
            Type* pt = fn_param(fn, off + i);
            if (!common) {
                common = pt;
            } else if (!type_strict_equals(common, pt)) {
                all_same = false;
                break;
            }
        }
        expected_list[i] = all_same ? common : NULL;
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
            if (i < 6) {
                arg_types[i] = t;
            }
        }
    }
    // 直接の引数でない場所に残った保留は、曖昧エラーにする
    fail_deferred_funcrefs(node->args);
    defer_funcref = saved_defer;
    return winner;
}

// 可変引数の min / max（step 92）。spell には可変引数の構文が無い
// ため、print / exit と同じく型検査で扱う組み込みにする。意味論は
// 配列メソッドと正確に一致する（`__lt__` で順序が決まる型に使える、
// 要素型が揃わなければ位置つきエラー、型不明が絡めば緩く通す）。
// 引数の個数に上限は設けない。通常の関数呼び出しの6個上限は ABI の
// レジスタ渡しに由来し、この形には当てはまらない。
// step 100: 書き換え先は専用ノード ND_MINMAX（codegen が一時
// スロット上で畳み込み、cmov で選ぶ。割り当てなし）。ただし検証は
// 従来どおり配列リテラルへの `.min()` / `.max()` の形で行い、受理
// 範囲と診断を step 92 と正確に一致させる。評価は「各引数は1回だけ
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
    // 2個以上は専用ノード ND_MINMAX へ書き換える（step 100）。検証は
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

// ---- print の複数値・オプション形（step 151） ----

static Node* make_print_str_call(Node* arg, Token* tok) {
    Node* out = create_node(ND_FUNCALL);
    out->name = "print_str";
    out->len = 9;
    out->args = arg;
    out->tok = tok;
    return out;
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

// [int] の値を専用経路で出す文（step 117）
static Node* print_int_array_stmt(Node* arg) {
    Node* out = create_node(ND_FUNCALL);
    out->name = "__print_int_array_no_newline";
    out->len = sizeof("__print_int_array_no_newline") - 1;
    out->args = arg;
    out->func = find_callable(NULL, out->name, out->len);
    out->tok = arg->tok;
    return out;
}

// print の値1個を文字列化する式を作る。
// [int] は呼び出し側が専用経路で扱う
static Node* print_value_conv_expr(Node* arg, Type* at) {
    if (at->kind == TY_TUPLE) {
        // タプル（step 157）はネイティブに文字列化する
        return tuple_str_expr(arg, at, arg->tok);
    }
    if (at->kind == TY_INF) {
        return make_inf_str_call(arg);
    }
    Class* klass = NULL;
    Function* method = NULL;
    if (at->kind == TY_UNKNOWN) {
        error_node(arg, "型が分からない値は print できません");
    } else if (!(klass = class_of(at)) || !(method = find_callable_arity(klass, "__str__", 7, 1))) {
        error_node(arg, "`%s`型の値は print できません", type_text(at));
    } else if (method->nparams != 1 || (method->return_type && method->return_type->kind != TY_UNKNOWN && !(method->return_type->kind == TY_CLASS && method->return_type->klass == find_class("str", 3)))) {
        error_node(arg, "クラス`%.*s`の`__str__`は引数を取らず、`str`を返す必要があります", klass->len, klass->name);
    }
    Node* conv = create_node(ND_MCALL);
    conv->name = "__str__";
    conv->len = 7;
    conv->left_child = arg;
    conv->klass = klass;
    conv->func = method;
    conv->tok = arg->tok;
    return conv;
}

// print の値1個分の出力文を作る（[int] は専用経路、それ以外は
// 文字列化して print_str で出す）
static Node* print_multi_value_stmt(Node* arg, Type* at) {
    if (at->kind == TY_ARRAY && at->elem && at->elem->kind == TY_INT) {
        return print_int_array_stmt(arg);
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

// ---- タプル（step 157）: ネイティブ式の組み立て ----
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
    Node* acc = str_lit_checked(tok, "(", 1);
    for (int i = 0; i < tt->count; i++) {
        Node* base = i == 0 ? tc_slot_assign(off, recv, tt, tok)
                            : tc_slot_node(off, tt, tok);
        Node* er = tuple_elem_read(base, tt, i, tok);
        acc = str_concat(acc, elem_str_expr(er, tt->elems[i], tok), tok);
        if (i + 1 < tt->count) {
            acc = str_concat(acc, str_lit_checked(tok, ", ", 2), tok);
        } else if (tt->count == 1) {
            acc = str_concat(acc, str_lit_checked(tok, ",", 1), tok);
        }
    }
    acc = str_concat(acc, str_lit_checked(tok, ")", 1), tok);
    return acc;
}

// 要素1つのハッシュ: タプルは再帰、それ以外は `__hash__` の
// メソッド呼び出し（無ければタプルはハッシュできない）
static Node* elem_hash_expr(Node* e, Type* et, Token* tok) {
    if (et && et->kind == TY_TUPLE) {
        return tuple_hash_expr(e, et, tok);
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
// （h = 5381 から始め、要素ごとに h = h * 33 + 要素ハッシュ）
static Node* tuple_hash_expr(Node* recv, Type* tt, Token* tok) {
    int off = tc_temp_slot();
    Node* acc = num_node(5381, tok);
    for (int i = 0; i < tt->count; i++) {
        Node* base = i == 0 ? tc_slot_assign(off, recv, tt, tok)
                            : tc_slot_node(off, tt, tok);
        Node* er = tuple_elem_read(base, tt, i, tok);
        Node* eh = elem_hash_expr(er, tt->elems[i], tok);
        acc = int_binop_typed(OP_ADD,
            int_binop_typed(OP_MUL, acc, num_node(33, tok), tok), eh, tok);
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

// 位置引数が2個以上、または名前つき引数（sep / end）がある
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
        int* val_offs = malloc(sizeof(int) * nargs);
        bool* val_is_iarr = malloc(sizeof(bool) * nargs);
        int sep_off = -1;
        int end_off = -1;
        for (int i = 0; i < nargs; i++) {
            val_offs[i] = tc_temp_slot();
            val_is_iarr[i] = arg_types[i]->kind == TY_ARRAY
                && arg_types[i]->elem && arg_types[i]->elem->kind == TY_INT;
            Node* asg;
            if (val_is_iarr[i]) {
                asg = tc_slot_assign(val_offs[i], bind_copy(args[i], arg_types[i]),
                                     arg_types[i], args[i]->tok);
            } else {
                asg = tc_slot_assign(val_offs[i],
                                     print_value_conv_expr(args[i], arg_types[i]),
                                     str_ty, args[i]->tok);
            }
            *tail = asg;
            tail = &asg->next;
        }
        for (int k = 0; k < n_named_values; k++) {
            int off = tc_temp_slot();
            Node* asg = tc_slot_assign(off, named_values[k], str_ty, node->tok);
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
            Node* stmt = val_is_iarr[i]
                ? print_int_array_stmt(tc_slot_node(val_offs[i], arg_types[i], args[i]->tok))
                : make_print_str_call(tc_slot_node(val_offs[i], str_ty, args[i]->tok), args[i]->tok);
            *tail = stmt;
            tail = &stmt->next;
        }
        Node* end_stmt = end_value
            ? make_print_str_call(tc_slot_node(end_off, str_ty, node->tok), node->tok)
            : make_putchar_call(10, node->tok);
        *tail = end_stmt;
        free(val_offs);
        free(val_is_iarr);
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

static Type* check_change_extreme(Node* node, bool minimum) {
    Node* target = node->args;
    Node* candidate = target ? target->next : NULL;
    if (!candidate || candidate->next) {
        error_node(node, "`%.*s`には引数が2個必要です", node->len, node->name);
        return bool_type();
    }
    target->next = NULL;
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
    return bool_type();
}

// step 203: 標準の変換と出力を通る場合だけ整数を直接出力する。
static bool can_print_int_directly(Function* conversion) {
    Function* println = find_callable(NULL, "__println", 9);
    Function* print_str = find_callable(NULL, "print_str", 9);
    return conversion->from_prelude && !find_callable(NULL, "str", 3)
        && println && println->from_prelude
        && count_callables(NULL, "__println", 9) == 1
        && print_str && print_str->from_prelude
        && count_callables(NULL, "print_str", 9) == 1
        && !find_callable(NULL, "putchar", 7) && !find_class("putchar", 7);
}

static Type* check_funcall(Node* node, Type* expected) {
    if (node->builtin == BUILTIN_PRINT_INT || node->builtin == BUILTIN_PRINT_STR) {
        check_node(node->args);
        return &ty_void;
    }
    if (node->builtin == BUILTIN_CHAR_ARRAY_EQ || node->builtin == BUILTIN_INT_ARRAY_EQ
            || node->builtin == BUILTIN_STR_FIND || node->builtin == BUILTIN_STR_LT) {
        check_node(node->args);
        check_node(node->args->next);
        return node->builtin == BUILTIN_STR_FIND ? &ty_int : bool_type();
    }
    if (node->builtin == BUILTIN_INT_ARRAY_COUNT || node->builtin == BUILTIN_INT_ARRAY_MAX) {
        check_node(node->args);
        check_node(node->args->next);
        return &ty_int;
    }
    if (node->builtin == BUILTIN_INT_TO_STR || node->builtin == BUILTIN_STR_UPPER) {
        check_node(node->args);
        return find_class("str", 3)->type;
    }
    // print の名前つき引数（step 151）: 利用者定義の print（関数・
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
    // 同名の定義が複数ある場合はオーバーロード解決へ（step 91）
    if (count_callables(NULL, node->name, node->len) >= 2) {
        Type* arg_types[6];
        int nargs = 0;
        Function* callee = resolve_overloaded_call(node, NULL, node->name, node->len, arg_types, &nargs);
        if (!callee) {
            return &ty_unknown;
        }
        node->func = callee;
        // inf 型の引数への int の受け渡しは広げる（step 112）
        widen_args(node->args, callee->param_types, arg_types, nargs);
        Node* arg_cur = node->args;
        for (int i = 0; i < nargs && i < callee->nparams && i < 6; i++, arg_cur = arg_cur ? arg_cur->next : NULL) {
            Type* pt = callee->param_types[i];
            if (pt && arg_types[i]->kind != TY_UNKNOWN) {
                if (!type_equals(pt, arg_types[i])) {
                    error_node(node, "関数`%.*s`の引数には`%s`が必要ですが、`%s`が指定されています%s", node->len, node->name, type_text(pt), type_text(arg_types[i]), defaulted_lambda_suffix(arg_types[i]));
                } else {
                    check_callback_type(arg_cur ? arg_cur : node, pt, arg_types[i]);
                }
            }
        }
        prepare_boundary_args(node, callee, 0);
        // 借用引数（step 106）: rw 引数への渡し方を仕上げる
        apply_borrow_args(node, callee, 0);
        return checked_return_type(callee);
    }
    Function* callee = find_callable(NULL, node->name, node->len);
    Class* klass = callee ? NULL : find_class(node->name, node->len);
    BuiltinInfo* builtin = (callee || klass) ? NULL : find_builtin(node->name, node->len);
    // min / max は可変引数の組み込み（step 92）。ユーザ定義の関数・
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
    // print の複数値・オプション形（step 151）: 位置引数が2個以上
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
    // 引数の期待型を先に用意する（引数位置のラムダの型を決めるため）
    Type* expected_list[6] = {};
    if (callee) {
        for (int i = 0; i < callee->nparams && i < 6; i++) {
            expected_list[i] = callee->param_types[i];
        }
    } else if (builtin) {
        for (int i = 0; i < builtin->nparams; i++) {
            expected_list[i] = builtin->params[i];
        }
    } else if (klass) {
        Function* init = find_callable(klass, "__init__", 8);
        if (init) {
            for (int i = 0; i + 1 < init->nparams && i < 6; i++) {
                expected_list[i] = init->param_types[i + 1];
            }
        }
    }
    Type* arg_types[6];
    int nargs = check_args_expected(node->args, arg_types, expected_list);
    // int(x) / inf(x) の明示変換（step 112）。既存機構にプリミティブ
    // 型の変換が無いため、型検査で専用ノードへ書き換える最小の形で
    // 実装する。ユーザ定義の関数があればそちらが優先される
    // （min / max と同じ方針）。`int` は prelude の int クラスとして
    // 見つかるため、そのクラス自身の場合だけ変換として扱う
    {
        bool is_int_name = node->len == 3 && !memcmp(node->name, "int", 3);
        bool is_inf_name = node->len == 3 && !memcmp(node->name, "inf", 3);
        Class* int_class = find_class("int", 3);
        Type* at = nargs == 1 ? arg_types[0] : &ty_unknown;
        // 変換として扱うのは、変換が意味を持つ引数の型の場合だけ。
        // それ以外（int(int) など）は従来どおり通常の解決へ流す
        bool conv = !callee && !builtin && nargs == 1
            && ((is_int_name && klass == int_class && at->kind == TY_INF)
                || (is_inf_name && (at->kind == TY_INT || at->kind == TY_INF)));
        if (conv) {
            Node* arg = node->args;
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
    // inf 型の引数への int の受け渡しは広げる（step 112）
    widen_args(node->args, expected_list, arg_types, nargs);
    bool is_print = node->len == 5 && !memcmp(node->name, "print", 5);
    bool is_eprint = node->len == 6 && !memcmp(node->name, "eprint", 6);
    // debug()（step 142）: debug モードでのみ stderr へ出す組み込み。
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
            if (at->kind != TY_INF && at->kind != TY_TUPLE) {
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
            // inf 型の表示は prelude の __inf_str へ寄せる（step 112）
            node->args = make_inf_str_call(node->args);
            if (is_eprint || is_debug) {
                node->name = "__eprintln";
                node->len = 10;
            } else {
                node->name = "__println";
                node->len = 9;
            }
            return &ty_void;
        }
        if (is_print && at->kind == TY_ARRAY && at->elem && at->elem->kind == TY_INT) {
            // [int] の print は、要素ごとの __str__ を経ずに prelude
            // の専用関数へ振り替える（step 117）。対象は出力文に
            // 由来する print だけで、利用者が直接書いた __str__
            // 呼び出しは従来どおり。出力は従来とバイト単位で同一
            node->name = "__print_int_array";
            node->len = 17;
            node->func = find_callable(NULL, "__print_int_array", 17);
            return &ty_void;
        }
        if (at->kind == TY_TUPLE) {
            // タプル（step 157）はネイティブに文字列化する
            node->args = tuple_str_expr(node->args, at, node->tok);
            if (is_eprint || is_debug) {
                node->name = "__eprintln";
                node->len = 10;
            } else {
                node->name = "__println";
                node->len = 9;
            }
            return &ty_void;
        }
        Class* klass = class_of(at);
        Function* method = klass ? find_callable_arity(klass, "__str__", 7, 1) : NULL;
        if (!method) {
            error_node(node, "`%s`型の値は %.*s できません", type_text(at), node->len, node->name);
            return &ty_void;
        }
        if (method->nparams != 1 || (method->return_type && method->return_type->kind != TY_UNKNOWN && !(method->return_type->kind == TY_CLASS && method->return_type->klass == find_class("str", 3)))) {
            error_node(node, "クラス`%.*s`の`__str__`は引数を取らず、`str`を返す必要があります", klass->len, klass->name);
        } else if (is_print && at->kind == TY_INT && can_print_int_directly(method)) {
            node->builtin = BUILTIN_PRINT_INT;
            return &ty_void;
        }
        Node* conv = calloc(1, sizeof(Node));
        conv->kind = ND_MCALL;
        conv->name = "__str__";
        conv->len = 7;
        conv->left_child = node->args;
        conv->klass = klass;
        conv->func = method;
        node->args = conv;
        if (is_eprint || is_debug) {
            node->name = "__eprintln";
            node->len = 10;
        } else {
            node->name = "__println";
            node->len = 9;
        }
        return &ty_void;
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
            // 引数の省略は exit(0) と同じ（step 138）。0 の引数を補い、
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
            return check_construct(node, klass, arg_types, nargs, expected);
        }
        if (builtin) {
            node->builtin = builtin->id;
            if (nargs != builtin->nparams) {
                error_node(node, "関数`%.*s`の引数は%d個ですが、%d個が指定されています", node->len, node->name, builtin->nparams, nargs);
            }
            for (int i = 0; i < nargs && i < builtin->nparams; i++) {
                Type* pt = builtin->params[i];
                if (pt && arg_types[i]->kind != TY_UNKNOWN && !type_equals(pt, arg_types[i])) {
                    error_node(node, "関数`%.*s`の引数には`%s`が必要ですが、`%s`が指定されています", node->len, node->name, type_text(pt), type_text(arg_types[i]));
                }
            }
            return builtin->ret;
        }
        ExternInfo* ext = find_extern(node->name, node->len);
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
        // 漏らさずここで止める（step 88）
        error_undef_func(node);
        return &ty_unknown;
    }
    if (nargs != callee->nparams) {
        error_node(node, "関数`%.*s`の引数は%d個ですが、%d個が指定されています", node->len, node->name, callee->nparams, nargs);
    }
    Node* arg_cur = node->args;
    for (int i = 0; i < nargs && i < callee->nparams && i < 6; i++, arg_cur = arg_cur ? arg_cur->next : NULL) {
        Type* pt = callee->param_types[i];
        if (pt && arg_types[i]->kind != TY_UNKNOWN) {
            if (!type_equals(pt, arg_types[i])) {
                error_node(node, "関数`%.*s`の引数には`%s`が必要ですが、`%s`が指定されています%s", node->len, node->name, type_text(pt), type_text(arg_types[i]), defaulted_lambda_suffix(arg_types[i]));
            } else {
                check_callback_type(arg_cur ? arg_cur : node, pt, arg_types[i]);
            }
        }
    }
    // chr の定数範囲チェック（step 104）: 解決先が prelude の chr の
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
    // 借用引数（step 106）: rw 引数への渡し方を仕上げる
    apply_borrow_args(node, callee, 0);
    // 解決先を記録する。codegen はこれを見てラベルを出す（step 91）
    node->func = callee;
    return checked_return_type(callee);
}


static Type* finalize_empty_array_receiver(Node* node, Type* obj);

static bool check_field_access(Node* node, Class* klass, Field* field) {
    if (!field->is_private) {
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

// レシーバの型が検査済みのメンバアクセス（step 159 で `.enum`
// 糖衣の判定と共有するため分けた。レシーバを二重に検査しない）
static Type* check_member_typed(Node* node, Type* obj, Type* expected) {
    if (obj->kind == TY_UNKNOWN) {
        if (node->len == 3 && !memcmp(node->name, "len", 3)) {
            node->kind = ND_LEN;
            return &ty_int;
        }
        // 型が分からないまま通すと、フィールドの解決できないノードが
        // codegen に渡って壊れた生成物になる（step 88）。メソッドと
        // 同じく、型を明示してもらう
        error_node(node, "型が分からない値にフィールド`%.*s`は使えません（型注釈で型を明示してください）", node->len, node->name);
        return &ty_unknown;
    }
    if (obj->kind == TY_ARRAY && node->len == 3 && !memcmp(node->name, "len", 3)) {
        // 内包表記の集約融合（step 135）: `[..].len`（括弧なし）は
        // 数えるだけのループへ差し替える
        if (!comp_fusion_disabled() && node->left_child->kind == ND_BLOCK
                && node->left_child->comp_block) {
            Type* fused = comp_fuse_into(node, node->left_child, COMP_OP_LEN);
            if (fused) {
                return fused;
            }
        }
        // Dict getitem の read-through（step 127）: 格納実体から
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
    // ならないため最大で1件しかない（step 91）
    Function* method = NULL;
    Function* any_method = NULL;
    for (Function* fn = functions; fn; fn = fn->next) {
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
        node->func = method;
        // 関数型が期待される位置の括弧なしメソッドは、メソッド値を
        // 取り出そうとした形として案内する（step 170）。フィールド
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
        // 内包表記でのみ糖衣として働く（step 159）
        error_node(node, "`.enum`はループ頭と内包表記でのみ使えます（値として取り出すことはできません）");
        return &ty_unknown;
    }
    error_node(node, "クラス`%.*s`にフィールド`%.*s`は定義されていません", klass->len, klass->name, node->len, node->name);
    return &ty_unknown;
}

static Type* check_member(Node* node, Type* expected) {
    return check_member_typed(node, check_node(node->left_child), expected);
}

// 配列への append（step 65）。prelude のメソッドではなく、型検査で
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
        Type* recorded = local_types[layout_frame_slot_index(root->offset)];
        if (!recorded || recorded->kind != TY_ARRAY) {
            return false;
        }
        local_types[layout_frame_slot_index(root->offset)] = replace_type_at_depth(recorded, depth, refined_recv);
        root->type = local_types[layout_frame_slot_index(root->offset)];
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
// （step 87）
static void refine_append_target(Node* recv, Type* arg) {
    refine_array_place(recv, array_type(arg));
}

// 要素型に unknown を含む空配列へ `len` / `append` 以外のメソッドを
// 呼ぶ際、既定化した要素型をレシーバ変数にも確定させる（step 172 fix P2-4）。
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
        || (recv->kind == ND_MEMBER && !recv->func);
    if (!lvalue) {
        error_node(node, "`append`の対象は変数・フィールド・配列の要素でなければなりません");
    }
    // 借用引数（step 106）: 読み取り専用の引数への append は禁止
    if (place_borrow_kind(recv) == BORROW_RO) {
        Node* root = place_root(recv);
        error_node(node, "読み取り専用の引数`%.*s`は書き換えられません", root->len, root->name);
    }
    Type* expected_list[6] = {};
    // [char] へ追加する値は int の文字コード（step 104）
    expected_list[0] = elem_value_type(obj->elem);
    Type* arg_types[6];
    int nargs = check_args_expected(node->args, arg_types, expected_list);
    // inf 型の要素への int の追加は広げる（step 112）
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
    // 束縛コピー（step 96）: 追加する値が配列なら、受け側と独立な
    // 複製を追加する
    if (nargs == 1) {
        node->args = bind_copy(node->args, arg_types[0]);
    }
    node->kind = ND_APPEND;
    // Drop（step 101）: 本物の append である印。成長時の古いブロック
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
    // 一時キー射影（step 119）で作った読み取りブロックが対象なら、
    // 通常の __getitem__ 呼び出しへ組み直してから従来の判定へ進む
    if (target->kind == ND_BLOCK && target->proj_key) {
        Node* undo = dict_proj_undo(target);
        if (undo) {
            target = undo;
        }
    }
    if (target->kind == ND_MCALL && target->func
            && target->len == 11 && !memcmp(target->name, "__getitem__", 11)) {
        Node* idx = malloc(sizeof(Node));
        memcpy(idx, target->args, sizeof(Node));
        idx->next = NULL;
        if (target->left_child->type && is_str_type(target->left_child->type)) {
            // str への矢印代入も値セマンティクスガード経由
            // （step 145）。読み取り専用借用を根に持つ場所は、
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
    // 借用引数（step 106）: この代入は check_assign を通らないため、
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
        Type* recorded = local_types[layout_frame_slot_index(target->offset)];
        check_assign_type(target, recorded, elem);
        if (!recorded && elem->kind != TY_UNKNOWN) {
            local_types[layout_frame_slot_index(target->offset)] = elem;
        }
        target->type = local_types[layout_frame_slot_index(target->offset)];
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
    }
    // ND_MEMBER（フィールド）への代入は check_assign と同様に型照合しない
    tc_mark_assigned_target(target);
    return elem;
}

// 配列への `<-`（step 130）: `a <- x` は `a.append(x)` の糖衣として、
// check_append と同じ検証を経て ND_APPEND へ書き換える。対象が Dict
// の要素（`__getitem__` 呼び出しへ書き換え済み）なら、step 108/126b
// の書き戻し・融合の組み立て（check_mcall_dict_elem）に、合成した
// append 呼び出しの形で渡す。そちらは引数を未検査で受ける前提の
// ため、この関数では Dict 経路に限り値側 b をまだ検査しない。対象が
// 通常の場所なら、b を要素型の期待つきで検査し、check_append の後段
// （inf の広げ・型照合・要素型の確定・束縛コピー）をそのままなぞる。
// 戻り値は append と同じ新しい長さ（int）
static Type* check_arrow_append(Node* node, Node* a, Node* b, Type* lt) {
    // 一時キー射影（step 119）の読み取りブロックが対象なら、通常の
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
        || (a->kind == ND_MEMBER && !a->func);
    if (!lvalue) {
        error_node(node, "`append`の対象は変数・フィールド・配列の要素でなければなりません");
    }
    // 借用引数（step 106）: 読み取り専用の引数への append は禁止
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
    // inf 型の要素への int の追加は広げる（step 112）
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
    // 束縛コピー（step 96）: 追加する値が配列なら、受け側と独立な
    // 複製を追加する
    node->args = bind_copy(b, rt);
    // Drop（step 101）: 本物の append である印（check_append と同じ）
    node->append_checked = true;
    return &ty_int;
}

// 矢印演算子（step 66）: `A <- B` と `A -> B` を、オペランドの型で
// dunder プロトコル呼び出し・代入・int の比較へ書き換える。演算子は
// 通常メソッドを直接呼ばず、step 42 の dunder 書き換えと同じ規則で
// プロトコルメソッドへだけ展開する（通常メソッドは dunder のラッパー）。
//   A <- B: 1) A.__push_back__(B)   2) A = B.__pop_front__()   3) A < (-B)
//   A -> B: 1) B.__push_front__(A)  2) B = A.__pop_back__()    3) A > (-B)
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
    Type* lt = check_node(a);
    // 配列への `<-` は append の糖衣（step 130）。push 側の dunder
    // 判定・pop 側より先に拾う（左が配列なら意味は append で確定
    // させる。Deque/Heap はクラス型なのでここには来ない）。値側の
    // 検査は check_arrow_append の側で行う
    if (left_arrow && lt->kind == TY_ARRAY) {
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

    // 3) 両辺が int なら比較（相手を符号反転したもの）。右辺のノードは
    // 1回だけ現れるので、評価はちょうど1回になる
    if (lt->kind == TY_INT && rt->kind == TY_INT) {
        Node* neg = create_node(ND_BINOP);
        neg->op.binop = OP_SUB;
        neg->tok = node->tok;
        neg->left_child = create_number_node(0);
        neg->right_child = b;
        neg->type = &ty_int;
        node->kind = ND_BINOP;
        node->op.binop = OP_LT;
        if (left_arrow) {
            node->left_child = a;
            node->right_child = neg;
        } else {
            node->left_child = neg;
            node->right_child = a;
        }
        return bool_type();
    }

    error_node(node, "`%s`型と`%s`型の値に演算子`%s`は使えません", type_text(lt), type_text(rt), opname);
    return &ty_unknown;
}

// prelude の Dict かどうか（実体化済みなら origin で判定する）。
// is_deque と同じ流儀（step 108）
static bool is_dict_class(Class* klass) {
    if (!klass) {
        return false;
    }
    Class* o = klass->origin ? klass->origin : klass;
    return (o->len == 4 && !memcmp(o->name, "Dict", 4));
}

// 型検査用の一時スロット（tc_temp_slot）の読み書きノードを作る
// （step 108）。記録型も合わせて入れておく（append の要素型確定
// などが local_types を引くため。apply_borrow_arg と同じ作法）
static Node* tc_slot_node(int off, Type* type, Token* tok) {
    if (layout_frame_slot_index(off) >= 0 && layout_frame_slot_index(off) < 1024 && type) {
        local_types[layout_frame_slot_index(off)] = type;
    }
    Node* n = create_node(ND_LVAR);
    n->offset = off;
    n->type = type;
    n->tok = tok;
    return n;
}

// 一時スロットへの合成代入（束縛コピーは呼び出し側で包む）。
// tc_slot_node が local_types へ型を記録する
static Node* tc_slot_assign(int off, Node* value, Type* type, Token* tok) {
    Node* a = create_node(ND_ASSIGN);
    a->left_child = tc_slot_node(off, type, tok);
    a->right_child = value;
    a->type = type;
    a->tok = tok;
    return a;
}

// メソッド呼び出しの借用を仕上げる（step 106）。レシーバが読み取り
// 専用の引数を根に持つ配列なら、self が ro で宣言されたメソッド
// だけ呼べる（通常の値からはどちらも呼べる）。レシーバの型が
// 配列でない場合は対象外: スカラ要素の読み取りは値そのもので
// 書き換え経路が無く、クラス要素の読み取りは参照（ポインタ相当）
// で、借用の読み取り専用は参照先までは伝播しない。レシーバと
// 引数への rw の適用もここで行う
static void finish_mcall_borrow(Node* node, Function* method) {
    Type* rt = node->left_child->type;
    if (rt && rt->kind == TY_ARRAY
            && place_borrow_kind(node->left_child) == BORROW_RO
            && method->param_borrow[0] != BORROW_RO) {
        Node* root = place_root(node->left_child);
        error_node(node, "読み取り専用の引数`%.*s`には、読み取り専用でないメソッド`%.*s`は呼べません", root->len, root->name, node->len, node->name);
    }
    prepare_boundary_args(node, method, 1);
    apply_borrow_arg(&node->left_child, method, 0, node);
    apply_borrow_args(node, method, 1);
}


// キャッシュ付き区間和（step 164）: [int] 配列への `sum(l..r)` /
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
    Type* arg_types[6];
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
            && arg->klass->len == 5 && !memcmp(arg->klass->name, "Range", 5)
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
    bool range_shape = rk && rk->len == 5 && !memcmp(rk->name, "Range", 5);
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

// step 172: 追加の型変数を持つ配列メソッド（sort_by / sorted_by / min_by /
// max_by / map）の判定と、順序比較可能性・ネスト本体検査の補助
static bool is_array_ext_method(char* name, int len, bool* needs_order, bool* is_map) {
    *needs_order = false;
    *is_map = false;
    if ((len == 7 && !memcmp(name, "sort_by", 7))
            || (len == 9 && !memcmp(name, "sorted_by", 9))
            || (len == 6 && !memcmp(name, "min_by", 6))
            || (len == 6 && !memcmp(name, "max_by", 6))) {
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
        case TY_INF:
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
// `__lt__` 判定の時点でオンデマンド検査して戻り型を確定する（step 172 / fix P2-2, P3-5）
static void check_function_body_nested(Function* fn) {
    if (!fn || fn->tc_done || fn->tc_in_progress || fn->is_lambda || fn->memo
            || (fn->klass && fn->klass->tparam_count > 0)) {
        return;
    }
    if (tc_nested_depth >= 64) {
        return;
    }
    Type* saved_types[1024];
    memcpy(saved_types, local_types, sizeof(local_types));
    bool saved_assigned[1024];
    memcpy(saved_assigned, tc_assigned, sizeof(tc_assigned));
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
    memcpy(local_types, saved_types, sizeof(local_types));
    memcpy(tc_assigned, saved_assigned, sizeof(tc_assigned));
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

// 追加の型変数を持つ配列メソッド（sort_by / sorted_by / min_by / max_by /
// map）の検査と __array_ext<T, U> への実体化（step 172）。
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
    Type* elem_val = (elem && elem->kind == TY_CHAR) ? &ty_int : elem;
    Type* fparams[1] = { elem_val };
    // map は外側の期待配列型 [U] の要素型をラムダ本体の期待戻り型へ
    // 伝播する（step 172 fix P3-6: 空 Dict・入れ子ラムダ・inf 拡張）
    Type* exp_ret = &ty_unknown;
    if (is_map && outer_expected && outer_expected->kind == TY_ARRAY
            && outer_expected->elem && outer_expected->elem->kind != TY_UNKNOWN
            && outer_expected->elem->kind != TY_VOID
            && !type_has_unknown(outer_expected->elem)
            && !type_has_var(outer_expected->elem)) {
        exp_ret = elem_value_type(outer_expected->elem);
    }
    Type* exp_fn = func_type(fparams, 1, exp_ret);
    Type* expected_list[6] = { exp_fn };
    Type* arg_types[6];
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
        Type* arg_types[6];
        int nargs = check_args(node->args, arg_types);
        if (nargs != 0) {
            error_node(node, "`len`の引数は0個ですが、%d個が指定されています", nargs);
        }
        node->kind = ND_LEN;
        return &ty_int;
    }
    if (obj->kind == TY_UNKNOWN) {
        Type* arg_types[6];
        check_args(node->args, arg_types);
        // 型が分からないまま通すと、メソッドが解決できないノードが
        // codegen に渡ってコンパイラが落ちる（step 88）。スライスの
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
    if (obj->kind == TY_INF) {
        // inf 型の値で使えるメソッドは `__str__` だけ（step 112）。
        // prelude の __inf_str への関数呼び出しへ書き換える
        if (node->len == 7 && !memcmp(node->name, "__str__", 7)) {
            Type* arg_types[6];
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
    // 同名のメソッドが複数ある場合はオーバーロード解決へ（step 91）
    if (count_callables(klass, node->name, node->len) >= 2) {
        Type* arg_types[6];
        int nargs = 0;
        Function* method = resolve_overloaded_call(node, klass, node->name, node->len, arg_types, &nargs);
        if (!method) {
            return &ty_unknown;
        }
        node->func = method;
        node->klass = klass;
        // inf 型の引数への int の受け渡しは広げる（step 112）
        widen_args(node->args, method->param_types + 1, arg_types, nargs);
        Node* arg_cur = node->args;
        for (int i = 0; i < nargs && i + 1 < method->nparams; i++, arg_cur = arg_cur ? arg_cur->next : NULL) {
            Type* pt = method->param_types[i + 1];
            if (pt && arg_types[i]->kind != TY_UNKNOWN) {
                if (!type_equals(pt, arg_types[i])) {
                    error_node(node, "クラス`%.*s`のメソッド`%.*s`の引数には`%s`が必要ですが、`%s`が指定されています%s", klass->len, klass->name, node->len, node->name, type_text(pt), type_text(arg_types[i]), defaulted_lambda_suffix(arg_types[i]));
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
    node->func = method;
    node->klass = klass;
    Type* expected_list[6] = {};
    for (int i = 0; i + 1 < method->nparams && i < 6; i++) {
        expected_list[i] = method->param_types[i + 1];
    }
    Type* arg_types[6];
    int nargs = check_args_expected(node->args, arg_types, expected_list);
    // inf 型の引数への int の受け渡しは広げる（step 112）
    widen_args(node->args, expected_list, arg_types, nargs);
    if (nargs != method->nparams - 1) {
        error_node(node, "クラス`%.*s`のメソッド`%.*s`の引数は%d個ですが、%d個が指定されています", klass->len, klass->name, node->len, node->name, method->nparams - 1, nargs);
    }
    Node* arg_cur = node->args;
    for (int i = 0; i < nargs && i + 1 < method->nparams; i++, arg_cur = arg_cur ? arg_cur->next : NULL) {
        Type* pt = method->param_types[i + 1];
        if (pt && arg_types[i]->kind != TY_UNKNOWN) {
            if (!type_equals(pt, arg_types[i])) {
                error_node(node, "クラス`%.*s`のメソッド`%.*s`の引数には`%s`が必要ですが、`%s`が指定されています%s", klass->len, klass->name, node->len, node->name, type_text(pt), type_text(arg_types[i]), defaulted_lambda_suffix(arg_types[i]));
            } else {
                check_callback_type(arg_cur ? arg_cur : node, pt, arg_types[i]);
            }
        }
    }
    finish_mcall_borrow(node, method);
    return checked_return_type(method);
}

// Dict の要素へのメソッド呼び出し（step 108）。配列は値セマンティクス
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
// ---- Dict 要素への append の融合（step 126b） ----
// `d[k].append(v)` の step 108 書き戻しは、要素の配列全体の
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
// ただし __init__ が自明（フィールドへの代入のみ。step 119 の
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

// Dict 要素への append 専用の組み立て（step 126b）。融合できない
// 場合は step 108 の書き戻し形を組み立てる（引数の検査は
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
        // バッキングは解放してよい（step 108 の一時コピーと
        // 同じ根拠。annot は名前のない一時スロット根を対象に
        // しないため、ここで直接立てる）
        call->append_free_old = true;
        Node* assign_r = tc_slot_assign(r_off, call, ret, tok);
        Node* block = create_node(ND_BLOCK);
        block->tok = tok;
        block->type = ret;
        Node* result = tc_slot_node(r_off, ret, tok);
        assign_d->next = assign_k;
        assign_k->next = assign_e;
        assign_e->next = assign_a;
        assign_a->next = assign_r;
        assign_r->next = result;
        block->body = assign_d;
        if (key_type && key_type->kind == TY_ARRAY) {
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

    // 従来形（step 108 の書き戻し）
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
    Node* result = tc_slot_node(r_off, ret, tok);
    assign_d->next = assign_k;
    assign_k->next = assign_v;
    assign_v->next = assign_r;
    assign_r->next = wb;
    wb->next = result;
    block->body = assign_d;
    DropVar* drops = NULL;
    if (key_type && key_type->kind == TY_ARRAY) {
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = k_off;
        dv->type = key_type;
        dv->next = drops;
        drops = dv;
    }
    if (obj->kind == TY_ARRAY) {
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
    // 要素への append は専用の組み立てへ（step 126b）
    if (node->len == 6 && !memcmp(node->name, "append", 6)
            && obj->kind == TY_ARRAY) {
        return check_dict_elem_append(node, obj);
    }
    // 要素の len() は read-through へ（step 127）。引数なしの形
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
    // 空の sum は 0（step 139）: 要素への sum 呼び出しも同じ形へ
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
    Node* result = tc_slot_node(r_off, ret, tok);
    assign_d->next = assign_k;
    assign_k->next = assign_v;
    assign_v->next = assign_r;
    assign_r->next = wb;
    wb->next = result;
    block->body = assign_d;
    DropVar* drops = NULL;
    if (key_type && key_type->kind == TY_ARRAY) {
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = k_off;
        dv->type = key_type;
        dv->next = drops;
        drops = dv;
    }
    if (obj->kind == TY_ARRAY) {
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

// タプルへのメソッド呼び出し（step 157）。タプルはクラスでは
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
    Type* obj = check_node(node->left_child);
    Node* recv = node->left_child;
    // タプルへのメソッド呼び出し（step 157）
    if (obj->kind == TY_TUPLE) {
        return check_tuple_mcall(node, obj);
    }
    // 一時キー射影（step 119）で作った読み取りブロックがレシーバ
    // のときは、step 108 の書き戻しが要るため、通常の __getitem__
    // 呼び出しへ組み直してから従来の判定へ進む
    if (recv->kind == ND_BLOCK && recv->proj_key) {
        Node* undo = dict_proj_undo(recv);
        if (undo) {
            node->left_child = undo;
            recv = undo;
        }
    }
    // 内包表記の集約融合（step 135）: レシーバが内包表記の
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
    // （step 108）
    Type* result;
    if (obj->kind != TY_UNKNOWN && recv->kind == ND_MCALL && recv->func
            && recv->len == 11 && !memcmp(recv->name, "__getitem__", 11)
            && is_dict_class(recv->klass)) {
        result = check_mcall_dict_elem(node, obj, outer_expected);
    } else {
        result = check_mcall_checked(node, obj, outer_expected);
    }
    // 空の sum は 0（step 139）: [int] / [inf] の sum 呼び出しを
    // 空チェック付きの形へ包む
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
    // 期待型が [char] のリテラル（step 104）: 要素は int の文字
    // コードで、格納は1バイトずつになる。文字列リテラルの糖衣展開
    // （desugar_string）がこの形で [char] を組み立てる
    if (elem_expected && elem_expected->kind == TY_CHAR) {
        for (Node* e = node->body; e; e = e->next) {
            Type* et = check_node(e);
            if (et->kind != TY_UNKNOWN && et->kind != TY_INT) {
                error_node(e, "型`[char]`の要素は`int`の文字コードですが、`%s`が含まれています", type_text(et));
            }
        }
        return array_type(&ty_char);
    }
    Type* elem = &ty_unknown;
    for (Node* e = node->body; e; e = e->next) {
        expected_type = elem_expected;
        Type* et = check_node(e);
        expected_type = NULL;
        reject_void_value(e, et);
        // 束縛コピー（step 96）: 要素が配列なら、リテラルと独立な
        // 複製を要素として入れる
        bind_copy_in_place(e, et);
        if (et->kind == TY_UNKNOWN) {
            continue;
        }
        if (elem->kind == TY_UNKNOWN) {
            elem = et;
            continue;
        }
        // int と inf の混在は inf へ広げて統一する（step 112）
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

// タプルリテラル（step 157）。要素を左から検査し、要素型の並びで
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
        // 束縛コピー（step 96 / 157）: 要素が配列・タプルなら、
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

// Dict リテラル（step 157）。キー型と値型は、期待型が Dict 型なら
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
        Class* o = expected->klass->origin ? expected->klass->origin : expected->klass;
        if (o->len == 4 && !memcmp(o->name, "Dict", 4)) {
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

// Pos2 / Pos3 かどうかと、その次元を返す（Pos でなければ 0）
static int pos_dim(Class* klass) {
    if (!klass) {
        return 0;
    }
    Class* o = klass->origin ? klass->origin : klass;
    if (o->len == 4 && !memcmp(o->name, "Pos2", 4)) {
        return 2;
    }
    if (o->len == 4 && !memcmp(o->name, "Pos3", 4)) {
        return 3;
    }
    return 0;
}

// ---- 安全添え字（step 81）と、Pos 添字の末尾 str の段で使う道具 ----

// str クラスかどうか
static bool is_str_type(Type* t) {
    if (!t || t->kind != TY_CLASS || !t->klass) {
        return false;
    }
    Class* o = t->klass->origin ? t->klass->origin : t->klass;
    return o->len == 3 && !memcmp(o->name, "str", 3);
}

// 要素の格納形式から、要素を値として読んだときの型（step 104）。
// [char] の要素は char のままでは値にならず、int の文字コードになる
static Type* elem_value_type(Type* elem) {
    return elem && elem->kind == TY_CHAR ? &ty_int : elem;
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

// 一時スロットを読むノード。型は local_types にも記録しておく
static Node* safe_slot(Node* at, int offset, Type* type) {
    Node* slot = create_node(ND_LVAR);
    slot->offset = offset;
    slot->tok = at->tok;
    slot->type = type;
    local_types[layout_frame_slot_index(offset)] = type;
    return slot;
}

static Node* safe_assign(Node* at, Node* slot, Node* value, Type* type) {
    Node* a = create_node(ND_ASSIGN);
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
    // いるときだけ評価されるため、範囲確認は混ぜない（step 114）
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
// 位置つきエラーにする（step 90。step 87 までは通常の添え字の連鎖
// として緩く通し、範囲外読みが静かに起きていた）。戻り値は要素の型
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
        // られない。step 88 の型不明メソッドと同じく、型注釈で型を
        // 明示するよう案内する位置つきエラーにする（step 90）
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
        if (cont->kind == TY_ARRAY && it->kind == TY_CLASS && pos_dim(it->klass) > 0) {
            int dim = pos_dim(it->klass);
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

// Pos 添字の糖衣（step 77）: 配列への `a[p]`（p は Pos2 / Pos3）を
// `a[p[0]][p[1]]`（Pos3 は3段）へ書き換える。深さは Pos の次元で
// 決め、配列の入れ子の深さと一致しなければエラーにする。p は一度
// だけ評価するため、パース時に確保された一時置き場（node->offset）
// へ退避する代入を、最初の要素取り出しのレシーバとして埋め込む
// （代入式の値が p 自身になる）。添字の p 自体は検査済みなので、
// 書き換え後のノードは再検査せず、手で型を確定させる
// （check_chain と同じ方針）
static Type* check_pos_index(Node* node, Type* lt, Type* it) {
    int dim = pos_dim(it->klass);
    int depth = 0;
    Type* elem = lt;
    while (elem->kind == TY_ARRAY) {
        depth++;
        elem = elem->elem;
    }
    // 末尾の str はもう1段と数える（step 81）: [str] への Pos2 は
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
    local_types[layout_frame_slot_index(node->offset)] = it;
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
            // 文字列への段（step 81）: 通常の `s[i]` と同じ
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
    // 最後の段が [char] の要素なら、値は int の文字コード（step 104）
    cur_elem = elem_value_type(cur_elem);
    Node* nxt = node->next;
    *node = *cur;
    node->next = nxt;
    node->type = cur_elem;
    return cur_elem;
}

// 添え字の対象の長さがコンパイル時に分かる形かどうか（step 114）。
// 配列リテラル（ND_ARRAY の array_len）と、個数が定数の
// [fill; n]（ND_NEWARRAY）が対象
static bool const_index_len(Node* e, long* out) {
    if (e->kind == ND_ARRAY) {
        *out = e->array_len;
        return true;
    }
    if (e->kind == ND_NEWARRAY) {
        long v;
        if (const_int_value(e->right_child, &v) && v >= 0) {
            *out = v;
            return true;
        }
    }
    return false;
}

// 添え字の定数チェック（step 114）: 添え字が定数で、対象の長さも
// コンパイル時に分かる場合、許可範囲（-len..len-1）の外なら
// 位置つきエラーにする。範囲内なら、配列については添え字を
// 正規化済みの非負定数へ書き換え、実行時の確認を省く印を付ける
// （str は __getitem__ 呼び出しへ書き換わるため、エラーの判定
// だけを行い、実行時の確認は prelude 側の添え字が担う）
static void check_index_const(Node* node, Type* lt) {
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
    if (ci < -len || ci >= len) {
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

static Type* check_index(Node* node) {
    Type* lt = check_node(node->left_child);
    Type* it = check_node(node->right_child);
    if (lt->kind == TY_TUPLE) {
        // タプルの添え字（step 157）: 定数だけが使え、要素型で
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
    if (lt->kind == TY_ARRAY && it->kind == TY_CLASS && pos_dim(it->klass) > 0) {
        return check_pos_index(node, lt, it);
    }
    if (it->kind == TY_INT) {
        check_index_const(node, lt);
    }
    if (lt->kind == TY_CLASS) {
        // Dict への一時キー射影（step 119）: キーがその場で作られる
        // 新鮮な構築なら、実体化を探査だけに置き換える。適用でき
        // なければ通常の __getitem__ 書き換えを続ける
        if (is_dict_class(class_of(lt))) {
            Type* proj = try_check_dict_getitem_proj(node, lt);
            if (proj) {
                return proj;
            }
        }
        Type* margs[1] = { it };
        bool merr = false;
        Function* method = resolve_method_soft(node, class_of(lt), "__getitem__", 11, margs, 1, &merr);
        if (merr) {
            return &ty_unknown;
        }
        if (!method) {
            error_node(node, "`%s`型の値に添え字は使えません", type_text(lt));
            return &ty_unknown;
        }
        return rewrite_to_mcall(node, lt, it, "__getitem__", 11, method);
    }
    if (lt->kind != TY_UNKNOWN && lt->kind != TY_ARRAY) {
        error_node(node, "`%s`型の値に添え字は使えません", type_text(lt));
    }
    if (it->kind != TY_UNKNOWN && it->kind != TY_INT) {
        error_node(node->right_child, "添え字には`int`が必要ですが、`%s`が指定されています", type_text(it));
    }
    // Dict getitem の read-through（step 127）: 基底が Dict の
    // __getitem__ で、要素型が配列でなく、添え字式が干渉フリー
    // （step 126b の quiet ゲートと同じ判定。スナップショットが
    // 取られる従来形と観測が一致する範囲）のときだけ、格納実体
    // から要素を直接読む形へ融合する。添え字式に呼び出し等の
    // 干渉があると、探査の後に添え字が評価される融合形では
    // Dict が書き換わり得て従来のスナップショット意味論と
    // ずれるため、従来形へ落とす
    if (lt->kind == TY_ARRAY && it->kind == TY_INT
            && !tc_read_fusion_suppress && !dict_read_fusion_disabled()
            && dict_read_getitem_base(node)) {
        Type* elem = elem_value_type(lt->elem);
        if (elem->kind != TY_ARRAY && elem->kind != TY_UNKNOWN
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

// ---- スライス（step 85） ----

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
    // 正規化済みの標準 [int] スライスだけを一括コピーへ送る。
    if (!spell_emit_c && lt->kind == TY_ARRAY && lt->elem->kind == TY_INT
            && fn->from_prelude && fn->klass == klass && klass->origin) {
        call->builtin = BUILTIN_INT_ARRAY_SLICE;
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

static Type* check_return(Node* node) {
    if (!node->left_child) {
        // 値なし return（step 136）。戻り型が既に確定している関数で
        // 値を返さないのは書き忘れなのでエラーにする。確定前なら
        // void への確定として記録して通す（末尾到達で落ちる経路の
        // 検査は従来どおり行わない）。記録しておかないと、後から
        // 値あり return が来たときに型だけが確定し、値なしで抜ける
        // 経路が無言で残ってしまう。`-> void` と宣言された関数では
        // 値なし return が正規の形なので常に通す（step 140）
        if (current_return && current_return->kind != TY_VOID) {
            error_node(node, "関数`%.*s`の戻り値は`%s`ですが、値なしで return しています", current_fn->len, current_fn->name, type_text(current_return));
        }
        current_bare_return = true;
        return &ty_unknown;
    }
    current_valued_return = true;
    // `-> void` の関数で値を返すのは宣言との矛盾（step 140）
    if (current_return && current_return->kind == TY_VOID) {
        error_node(node, "関数`%.*s`の戻り値は`void`ですが、値が返されています", current_fn->len, current_fn->name);
        return &ty_void;
    }
    expected_type = current_return;
    Type* rt = check_node(node->left_child);
    expected_type = NULL;
    // 値を返さない呼び出しの結果を return することはできない
    // （step 140）。注釈なし関数では戻り型が void に推論されて
    // しまうため、ここで止める
    if (rt->kind == TY_VOID) {
        error_node(node, "戻り値のない呼び出しは return できません");
        return &ty_void;
    }
    // inf 型の戻り値位置への int は広げる（step 112）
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
    // 束縛コピー（step 96）: 配列を返すときは、呼び出し側と独立な
    // 複製を返す。深さは返す値自身の型から決める（値の型が配列で
    // なければ、宣言・推論された戻り型の深さで包む）。
    // ただし、素のローカル変数（パラメータ含む）をそのまま返す
    // ときはコピーしない。step 96 のコピー規律のもとでは、ローカル
    // 変数の配列は常に関数の呼び出しが独占している（束縛のたびに
    // 複製され、外部へは複製でしか出ない）ので、return でフレーム
    // が消える以上、そのまま呼び出し側へ所有を移して安全。prelude
    // の __add__ や sorted のような「ローカルに作って返す」形で
    // 無駄な複製を避けるための省略。グローバル変数とキャプチャ
    // 変数は呼び出し後も残るので、従来どおりコピーする。
    // 例外はメソッドの self（第0パラメータ、スロット offset 8）:
    // self は借用で、レシーバの配列そのものは呼び出し側が持って
    // いる。`return self` を省略するとレシーバと戻り値が同じ配列
    // になってしまうので、self だけはコピーする（Luna 指摘）
    if (node->left_child) {
        Type* eff = current_return ? current_return : rt;
        Type* vt = rt->kind == TY_ARRAY || rt->kind == TY_TUPLE ? rt : eff;
        bool self_return = current_fn && current_fn->klass &&
            node->left_child->kind == ND_LVAR &&
            node->left_child->offset == layout_param_offset(0);
        // 借用モードのループ変数は反復対象の要素を借りているだけで
        // 所有しないため、所有移転はできない（step 101）。従来どおり
        // 複製して返す
        bool borrow_return = current_fn &&
            node->left_child->kind == ND_LVAR &&
            is_borrow_local(current_fn, node->left_child->offset);
        // 借用引数（step 106）も同じく、呼び出し側の所有物なので
        // 所有移転はできず、複製して返す
        bool borrowed_param_return = var_borrow_kind(node->left_child) != BORROW_NONE;
        // タプル（step 157）も配列と同じ値セマンティクスなので、
        // 同じ所有移転と複製の規則を適用する
        if (vt && tuple_inline_eligible(vt)) {
            if (current_fn && tuple_inline_eligible(current_fn->return_type)) {
                // step 173: 戻り値はレジスタ（rax, rdx, rcx, r8）で直接返すため箱詰めしない
                node->transfer_kind = TRANSFER_BITWISE;
            } else {
                node->left_child = make_tbox_node(node->left_child, vt, TUPLE_ALLOC_RETURN_BOX);
                node->transfer_kind = TRANSFER_INDEPENDENT_COPY;
            }
        } else if (vt && (vt->kind == TY_ARRAY || vt->kind == TY_TUPLE)) {
            if (node->left_child->kind == ND_LVAR && !self_return && !borrow_return && !borrowed_param_return) {
                // 所有移転（コピー省略）: 終了時ドロップ（step 101）で
                // 戻り値まで解放されないよう、codegen がドロップ前に
                // このスロットを 0 にする
                node->ret_move_offset = node->left_child->offset;
                node->transfer_kind = TRANSFER_OWNERSHIP;
            } else if (node->left_child->kind != ND_LVAR || self_return || borrow_return || borrowed_param_return) {
                node->left_child = bind_copy(node->left_child, vt);
            }
        }
    }
}

static Node* iter_slot_node(Node* for_node) {
    Node* slot = create_node(ND_LVAR);
    slot->offset = for_node->offset;
    return slot;
}

static Node* make_mcall(Node* receiver, Class* klass, Function* fn, const char* name, int len) {
    Node* call = create_node(ND_MCALL);
    call->left_child = receiver;
    call->klass = klass;
    call->func = fn;
    call->name = (char*)name;
    call->len = len;
    return call;
}

// 条件位置の真理値解釈（step 79）: 検査済みの式 expr（型 t）を、条件
// として使える形へ書き換えて返す。bool と int はそのまま使う。
// クラス・配列は `__bool__() -> bool` が定義されていれば、その呼び
// 出しへ書き換える。定義が無ければ位置つきエラーにする（以前は
// ポインタの真偽で常に真として黙って通っていた）
static Node* boolify(Node* expr, Type* t) {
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

// ---- 未定義変数の検出（step 79） ----
// パースは「代入で変数が生まれる」言語仕様のため、読み取りでも暗黙に
// 変数を登録してしまう。そこで型検査の前に、代入される名前を関数
// ごとに集めておき、どこでも代入されていない名前の読み取りをエラー
// にする。文同士の前後関係は見ない（関数全体・プログラム全体で
// 代入が存在すれば定義済みとする。前方参照を許すため）

typedef struct DefName DefName;
struct DefName {
    char* name;
    int len;
    int offset;   // ローカル用。グローバルでは -1
    Token* tok;   // 定義位置（タイポ候補の行表示用）
    bool input_decl;
    DefName* next;
};

typedef struct FnDefs FnDefs;
struct FnDefs {
    Function* fn;
    DefName* locals;
    FnDefs* next;
};

static FnDefs* fn_defs_list;
// プログラム全体で代入されるグローバルの名前
static DefName* global_defs;

static void def_add(DefName** list, Node* target, int offset) {
    for (DefName* d = *list; d; d = d->next) {
        if (d->len == target->len && d->offset == offset && !memcmp(d->name, target->name, d->len)) {
            return;
        }
    }
    DefName* d = calloc(1, sizeof(DefName));
    d->name = target->name;
    d->len = target->len;
    d->offset = offset;
    d->tok = target->tok;
    d->input_decl = target->input_decl;
    d->next = *list;
    *list = d;
}

static DefName* def_find(DefName* list, char* name, int len) {
    for (DefName* d = list; d; d = d->next) {
        if (d->len == len && !memcmp(d->name, name, len)) {
            return d;
        }
    }
    return NULL;
}

static DefName* def_find_offset(DefName* list, int offset) {
    for (DefName* d = list; d; d = d->next) {
        if (d->offset == offset) {
            return d;
        }
    }
    return NULL;
}

// 複数代入・分解代入の対象位置に現れた `_` か（捨て葉の判定）。
// 対象位置の `_` は経路によらず常に捨て葉で、定義として数えず
// 書き込みもしない（step 156 の Luna レビュー裁定）。したがって
// その後で `_` を読むと未定義変数エラーになる。単独代入の `_`
// （`_ = 5`）は対象外で、従来どおり通常の変数として扱う
static bool is_discard_target(Node* t) {
    return t && (t->kind == ND_LVAR || t->kind == ND_GVAR)
        && t->name && t->len == 1 && t->name[0] == '_';
}

// 代入先になりうる場所に直接現れた変数を、定義として記録する。
// in_multi は複数代入・分解代入の対象として呼ばれた場合で、この
// とき対象位置の `_` は捨て葉として定義に数えない
static void collect_def_target(Node* target, DefName** locals, bool in_multi) {
    if (!target) {
        return;
    }
    // 分解代入の対象グループ（step 156）は葉まで再帰して拾う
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

static void collect_defs_node(Node* node, DefName** locals) {
    if (!node) {
        return;
    }
    if (node->kind == ND_LAMBDA) {
        // ラムダ本体は別の関数として個別に集める。中には入らない
        collect_defs_node(node->next, locals);
        return;
    }
    if (node->kind == ND_ASSIGN) {
        // 複合代入（desugar 済み。step 147）: 対象は読まれる側でも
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
    } else if (node->kind == ND_FOR) {
        collect_def_target(node->left_child, locals, false);
    } else if (node->kind == ND_COMPREHENSION) {
        // 内包表記のループ変数は、そのスロットへの読み取りを定義
        // 済みとして扱うために拾う（step 95。照合はオフセット）
        collect_def_target(node->left_child, locals, false);
    } else if (node->kind == ND_ARROW_L || node->kind == ND_ARROW_R) {
        // 矢印は向きと型で代入先が決まる。収集の段階では判別できないが、
        // 代入先になりうる側は向きで決まっている（`A <- B` なら A、
        // `A -> B` なら B）。値として読まれる側は定義として拾わない
        // （step 87: `q <- misspelled` のような値側の未定義変数が
        // 定義済み扱いになって検査をすり抜けていた）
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
    // 内包表記の分解代入（step 159）は本体の連鎖に入っていない
    // ため、葉の定義をここで拾う（for 文の分解は本体の先頭に
    // あるので通常の走査で拾える）
    if (node->kind == ND_COMPREHENSION && node->unpack_stmt) {
        collect_defs_node(node->unpack_stmt, locals);
    }
    // print の名前つき引数（step 151）は代入式の形で保持されている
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
    for (FnDefs* fd = fn_defs_list; fd; fd = fd->next) {
        if (fd->fn == fn) {
            return;
        }
    }
    FnDefs* fd = calloc(1, sizeof(FnDefs));
    fd->fn = fn;
    fd->next = fn_defs_list;
    fn_defs_list = fd;
    collect_defs_node(fn->body, &fd->locals);
}

static DefName* local_defs_of(Function* fn) {
    for (FnDefs* fd = fn_defs_list; fd; fd = fd->next) {
        if (fd->fn == fn) {
            return fd->locals;
        }
    }
    return NULL;
}

static DefName* current_local_defs() {
    return local_defs_of(current_fn);
}

// ラムダ本体で未定義になった名前が、外側の関数で束縛される
// ローカルか、後から束縛されるグローバルかを判定し、相互参照・
// 初期化前参照として案内する（step 170）。捕捉は作成時点のコピー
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
    if (def_find(global_defs, node->name, node->len)) {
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
    const char* best_name = NULL;
    int best_len = 0;
    long best_line = 0;
    int best_dist = 1 << 20;
    int second_dist = 1 << 20;
    if (node->len >= 2) {
        DefName* lists[2] = { current_local_defs(), global_defs };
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
    // step 102: 同名の定義が関数の中にある場合は、その定義がブロックの
    // 中（または後の行）にあって、ここからは見えないというヒントを出す
    for (DefName* d = current_local_defs(); d; d = d->next) {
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
        ExternInfo* table = extern_table();
        for (int i = 0; i < 8; i++) {
            undef_func_candidate(node, table[i].name, (int)strlen(table[i].name), &best_name, &best_len, &best_dist, &second_dist);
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
// その葉を返す（step 156）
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
    if (node->kind == ND_ASSIGN && is_loop_var(node->left_child, var)) {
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

// 書き戻し文（連鎖でもよい）を作るメーカー。単独ループ変数の
// 書き戻し（step 58 / 98 / 110）と、ループ分解の葉の書き戻し
// （step 160。再構成した要素の格納）で共用する
typedef Node* (*LoopWritebackMaker)(void* ctx);

static Node* stmt_chain_tail(Node* n) {
    while (n->next) {
        n = n->next;
    }
    return n;
}

// このループ宛の break / continue を「書き戻してから break / continue」に
// 書き換える。深さ指定（step 137）に対応するため、入れ子のループ本体へも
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

// プロトコル経路（step 58）の単独ループ変数の書き戻しメーカー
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

// 借用モード（step 98）: 反復対象が「実在の格納場所から辿れる配列」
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
// 要素サイズを判断するのに要る。step 104 の [char] で必要になった）
static Node* borrow_slot_node(Node* for_node, int offset) {
    Node* slot = create_node(ND_LVAR);
    slot->offset = offset;
    slot->tok = for_node->tok;
    slot->type = local_types[layout_frame_slot_index(offset)];
    return slot;
}

// 借用モードの書き戻し文 `arr[idx - 1] = var` を作る（添え字は本体
// の前に進めてあるので、現在の要素は idx - 1）。右辺は束縛の原則
// どおり bind_copy で包む（要素が配列なら複製して格納する）。
// 本体の末尾に足す分は再検査されない（step 58 の末尾 set_current と
// 同じ位置）ため完成した形で作る。break / continue の直前へ差し込む
// 分は check_node（本体）で通常の check_assign を通るが、ND_COPY は
// expr_is_fresh なので二重コピーにはならない
static Node* make_borrow_writeback(Node* for_node, Type* elem) {
    Node* var = for_node->left_child;
    Node* var_read = create_node(var->kind);
    var_read->offset = var->offset;
    var_read->name = var->name;
    var_read->len = var->len;
    var_read->tok = var->tok;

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
    // 構造上つねに範囲内のため範囲確認は混ぜない（step 114）
    lhs->idx_trusted = true;
    lhs->tok = for_node->tok;

    Node* assign = create_node(ND_ASSIGN);
    assign->left_child = lhs;
    assign->right_child = bind_copy(var_read, elem);
    assign->tok = for_node->tok;
    return assign;
}

// 借用モード（step 98）の単独ループ変数の書き戻しメーカー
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

// ---- 文字列ループの特殊化（step 110）の書き戻し部品 ----
//
// プロトコル経路の StrIter.__set_current__ と同じ意味論を、内部の
// 文字配列への直接書き込みで実現する:
//   if (0 < var._chars.len) { chars[idx - 1] = var._chars[0]; }
// （v.len > 0 のときだけ v の先頭の文字で置き換える。str の len は
// _chars の長さそのもの）。chars は特殊化が開始時点で捕捉した
// 反復対象の _chars スロット、idx は進めてある添え字（現在の要素
// は idx - 1）。ノードは検査前の形で作り、本体と一緒に check_node
// を通す（借用モードの書き戻しと同じ作法。_chars のフィールド
// 解決は check_member に任せる）

static Node* str_var_read(Node* var, Token* tok) {
    Node* r = create_node(var->kind);
    r->offset = var->offset;
    r->name = var->name;
    r->len = var->len;
    r->tok = tok;
    return r;
}

static Node* str_chars_member(Node* var, Token* tok) {
    Node* m = create_node(ND_MEMBER);
    m->left_child = str_var_read(var, tok);
    m->name = "_chars";
    m->len = 6;
    m->tok = tok;
    return m;
}

// var は書き戻す値を保持する変数（単独形はループ変数、`.enum`
// 分解形は要素の葉。step 160）
static Node* make_str_writeback(Node* for_node, int chars_off, Node* var) {
    Token* tok = for_node->tok;
    Node* len_node = create_node(ND_LEN);
    len_node->left_child = str_chars_member(var, tok);
    len_node->tok = tok;
    Node* zero = create_node(ND_NUM);
    zero->val = 0;
    zero->tok = tok;
    Node* cond = create_node(ND_BINOP);
    cond->op.binop = OP_LT;
    cond->left_child = zero;
    cond->right_child = len_node;
    cond->tok = tok;
    Node* sub = create_node(ND_BINOP);
    sub->op.binop = OP_SUB;
    sub->left_child = borrow_slot_node(for_node, for_node->idx_offset);
    Node* one = create_node(ND_NUM);
    one->val = 1;
    one->tok = tok;
    sub->right_child = one;
    sub->tok = tok;
    Node* lhs = create_node(ND_INDEX);
    lhs->left_child = borrow_slot_node(for_node, chars_off);
    lhs->right_child = sub;
    // str 借用ループの書き戻し: 添え字は直前に読んだ文字の位置で、
    // 構造上つねに範囲内のため範囲確認は混ぜない（step 114）
    lhs->idx_trusted = true;
    lhs->tok = tok;
    Node* rhs = create_node(ND_INDEX);
    rhs->left_child = str_chars_member(var, tok);
    // 書き戻す値の先頭文字の読み: 空でないことの条件の下でのみ
    // 評価される内部アクセスのため範囲確認は混ぜない（step 114）
    rhs->idx_trusted = true;
    Node* zero2 = create_node(ND_NUM);
    zero2->val = 0;
    zero2->tok = tok;
    rhs->right_child = zero2;
    rhs->tok = tok;
    Node* assign = create_node(ND_ASSIGN);
    assign->left_child = lhs;
    assign->right_child = rhs;
    assign->tok = tok;
    Node* blk = create_node(ND_BLOCK);
    blk->body = assign;
    blk->tok = tok;
    Node* ifn = create_node(ND_IF);
    ifn->cond = cond;
    ifn->then = blk;
    ifn->tok = tok;
    return ifn;
}

// 文字列ループ（step 110）の書き戻しメーカー
typedef struct {
    Node* for_node;
    int chars_off;
    Node* var;
} StrWb;

static Node* make_str_wb(void* ctx) {
    StrWb* w = ctx;
    return make_str_writeback(w->for_node, w->chars_off, w->var);
}

static void wrap_loop_exits_str(Node* node, Node* for_node, int chars_off, int dist, Node* host) {
    StrWb w = { for_node, chars_off, for_node->left_child };
    wrap_loop_exits_maker(node, make_str_wb, &w, dist, host);
}

// ---- ループ分解の葉の借用と書き戻し（step 160） ----
//
// step 159 の葉は値コピーで、書き換えが容器の要素へ戻らなかった。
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
        local_types[layout_frame_slot_index(node->left_child->offset)] = NULL;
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
            local_types[layout_frame_slot_index(leaves[i]->offset)] = NULL;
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
    if (t->kind == TY_CLASS && pos_dim(t->klass) > 0) {
        return pos_dim(t->klass) == nt ? &ty_int : NULL;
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
    local_types[layout_frame_slot_index(temp_off)] = type;
    Node* cap = tc_slot_assign(temp_off, source, type, tok);
    // 成分の借用退避: コピーしない（書き戻しの再構成で束縛
    // コピーされるため、ここで複製すると二重になる）
    cap->no_bind_copy = true;
    **tail = cap;
    *tail = &cap->next;
    bool assigned = target->kind != ND_TGROUP
        && !is_discard_target(target)
        && find_var_assign(loop_unpack_user_body(w->for_node), target);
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
    if (type->kind == TY_CLASS && pos_dim(type->klass) > 0) {
        Node* n = create_node(ND_FUNCALL);
        n->name = pos_dim(type->klass) == 2 ? "Pos2" : "Pos3";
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

// 葉への代入がある場合だけ、成分退避文を分解代入の直後へ差し込み、
// 書き戻しメーカーとして使える状態にする。代入が無い・形が合わない
// 場合は偽（書き戻しを付けない）
static bool loop_unpack_wb_prepare(LoopUnpackWb* w, Node* node, Type* elem) {
    memset(w, 0, sizeof(*w));
    w->for_node = node;
    w->elem = elem;
    w->ok = true;
    if (!node->unpack_stmt || !elem || elem->kind == TY_UNKNOWN) {
        return false;
    }
    if (!loop_unpack_leaf_assign(node)) {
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
    Node* sub = create_node(ND_BINOP);
    sub->op.binop = OP_SUB;
    sub->left_child = borrow_slot_node(for_node, for_node->idx_offset);
    Node* one = create_node(ND_NUM);
    one->val = 1;
    one->tok = for_node->tok;
    sub->right_child = one;
    sub->tok = for_node->tok;
    Node* lhs = create_node(ND_INDEX);
    lhs->left_child = borrow_slot_node(for_node, for_node->offset);
    lhs->right_child = sub;
    lhs->idx_trusted = true;
    lhs->tok = for_node->tok;
    Node* assign = create_node(ND_ASSIGN);
    assign->left_child = lhs;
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
// 倒してから break / continue」に書き換える。深さ指定（step 137）に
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

// ---- 共有 str の書き戻しガード（step 104）の部品 ----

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
static Node* make_capture_assign(int offset, Node* value) {
    local_types[layout_frame_slot_index(offset)] = value->type;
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
static Node* dup_place(Node* place, Node* left, Node* right) {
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
static Node* place_via_slots_off(int base_off, Node* place) {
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
static Node* make_copy_str_call(Node* arg, Type* str_type, Function* copy_fn) {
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
static bool is_assignable_place(Node* node) {
    switch (node->kind) {
        case ND_LVAR:
        case ND_GVAR:
        case ND_CAPVAR:
            return true;
        case ND_MEMBER:
            return !node->func && is_assignable_place(node->left_child);
        case ND_INDEX:
            return is_assignable_place(node->left_child);
        default:
            return false;
    }
}

// ---- affine 形式（step 115）の基盤 ----
//
// 値域証明で使う記号式「定数 + Σ 係数×原子」。原子は int 変数の
// 値（AFF_VAR）と配列変数の長さ（AFF_LEN）。係数の絶対値と定数
// の絶対値は AFF_COEFF_MAX 未満に保ち、あふれる計算は失敗として
// 扱う（証明を諦める方向に倒す）
#define AFF_COEFF_MAX (1L << 48)

static int aff_atom_cmp(const AffAtom* a, const AffAtom* b) {
    if (a->kind != b->kind) {
        return a->kind < b->kind ? -1 : 1;
    }
    if (a->global != b->global) {
        return a->global ? 1 : -1;
    }
    if (a->global) {
        int m = a->nlen < b->nlen ? a->nlen : b->nlen;
        int c = m > 0 ? memcmp(a->name, b->name, m) : 0;
        if (c != 0) {
            return c;
        }
        if (a->nlen != b->nlen) {
            return a->nlen < b->nlen ? -1 : 1;
        }
        return 0;
    }
    if (a->off != b->off) {
        return a->off < b->off ? -1 : 1;
    }
    return 0;
}

static bool aff_atom_eq(const AffAtom* a, const AffAtom* b) {
    return aff_atom_cmp(a, b) == 0;
}

// 原子列を正規形にする（整列・同原子の合算・係数 0 の除去）
static void aff_canon(AffForm* f) {
    for (int i = 0; i < f->n; i++) {
        for (int j = i + 1; j < f->n; j++) {
            if (aff_atom_cmp(&f->atoms[i], &f->atoms[j]) > 0) {
                AffAtom ta = f->atoms[i];
                f->atoms[i] = f->atoms[j];
                f->atoms[j] = ta;
                long tc = f->coeff[i];
                f->coeff[i] = f->coeff[j];
                f->coeff[j] = tc;
            }
        }
    }
    int w = 0;
    for (int i = 0; i < f->n; i++) {
        if (f->coeff[i] == 0) {
            continue;
        }
        if (w > 0 && aff_atom_eq(&f->atoms[w - 1], &f->atoms[i])) {
            f->coeff[w - 1] += f->coeff[i];
            if (f->coeff[w - 1] == 0) {
                w--;
            }
            continue;
        }
        f->atoms[w] = f->atoms[i];
        f->coeff[w] = f->coeff[i];
        w++;
    }
    f->n = w;
}

static void aff_const(AffForm* f, long c) {
    f->c = c;
    f->n = 0;
}

static bool aff_add_term(AffForm* f, const AffAtom* at, long coeff) {
    if (coeff == 0) {
        return true;
    }
    if (coeff > AFF_COEFF_MAX || coeff < -AFF_COEFF_MAX) {
        return false;
    }
    for (int i = 0; i < f->n; i++) {
        if (aff_atom_eq(&f->atoms[i], at)) {
            long nc;
            if (__builtin_add_overflow(f->coeff[i], coeff, &nc)) {
                return false;
            }
            if (nc > AFF_COEFF_MAX || nc < -AFF_COEFF_MAX) {
                return false;
            }
            f->coeff[i] = nc;
            aff_canon(f);
            return true;
        }
    }
    if (f->n >= AFF_MAX_ATOMS) {
        return false;
    }
    f->atoms[f->n] = *at;
    f->coeff[f->n] = coeff;
    f->n++;
    aff_canon(f);
    return true;
}

// out = a + sign * b（sign は +1 / -1）。定数項・係数の乗算と
// 加算は、上限チェックの前に long の範囲をあふれうる（定数項は
// 式の定数がそのまま入るため上限で抑えられていない）ので、
// 組み込みのあふれ判定で先に弾き、表現範囲外は失敗とする
static bool aff_combine(AffForm* out, const AffForm* a, const AffForm* b, long sign) {
    long bc, nc;
    if (__builtin_mul_overflow(b->c, sign, &bc)
            || __builtin_add_overflow(a->c, bc, &nc)) {
        return false;
    }
    if (nc > AFF_COEFF_MAX || nc < -AFF_COEFF_MAX) {
        return false;
    }
    *out = *a;
    out->c = nc;
    for (int i = 0; i < b->n; i++) {
        long sc;
        if (__builtin_mul_overflow(b->coeff[i], sign, &sc)) {
            return false;
        }
        if (!aff_add_term(out, &b->atoms[i], sc)) {
            return false;
        }
    }
    return true;
}

static bool aff_scale(AffForm* f, long k) {
    if (k == 0) {
        aff_const(f, 0);
        return true;
    }
    long nc;
    if (__builtin_mul_overflow(f->c, k, &nc)) {
        return false;
    }
    if (nc > AFF_COEFF_MAX || nc < -AFF_COEFF_MAX) {
        return false;
    }
    // 係数は全て先に計算し、あふれる場合は形式を壊さずに失敗する
    long ncoeff[AFF_MAX_ATOMS];
    for (int i = 0; i < f->n; i++) {
        long v;
        if (__builtin_mul_overflow(f->coeff[i], k, &v)) {
            return false;
        }
        if (v > AFF_COEFF_MAX || v < -AFF_COEFF_MAX) {
            return false;
        }
        ncoeff[i] = v;
    }
    f->c = nc;
    for (int i = 0; i < f->n; i++) {
        f->coeff[i] = ncoeff[i];
    }
    return true;
}

static bool aff_eq(const AffForm* a, const AffForm* b) {
    if (a->c != b->c || a->n != b->n) {
        return false;
    }
    for (int i = 0; i < a->n; i++) {
        if (!aff_atom_eq(&a->atoms[i], &b->atoms[i]) || a->coeff[i] != b->coeff[i]) {
            return false;
        }
    }
    return true;
}

static bool aff_mentions(const AffForm* f, const AffAtom* at) {
    for (int i = 0; i < f->n; i++) {
        if (aff_atom_eq(&f->atoms[i], at)) {
            return true;
        }
    }
    return false;
}

// 検査済みの int 式を affine 形式に直す。対象は、定数・int 変数
// の読み・配列変数の長さ（ND_LEN）・それらの + / - と定数倍だけ。
// それ以外（呼び出し・メンバ・捕捉変数・アドレス値など）は
// false を返し、証明の対象外にする。変数の読みが一時スロット
// （書き換えで合成されたスロット）を指す場合も形式には含める
// が、その原子が安定かどうかは証明側の安定性走査が判定する
static bool aff_form_of_expr(Node* e, AffForm* out) {
    if (!e) {
        return false;
    }
    long cv;
    if (const_int_value(e, &cv)) {
        aff_const(out, cv);
        return true;
    }
    switch (e->kind) {
    case ND_LVAR: {
        if (!e->type || e->type->kind != TY_INT) {
            return false;
        }
        AffAtom at = { AFF_VAR, false, e->offset, NULL, 0 };
        aff_const(out, 0);
        return aff_add_term(out, &at, 1);
    }
    case ND_GVAR: {
        if (!e->type || e->type->kind != TY_INT) {
            return false;
        }
        AffAtom at = { AFF_VAR, true, 0, e->name, e->len };
        aff_const(out, 0);
        return aff_add_term(out, &at, 1);
    }
    case ND_LEN: {
        Node* base = e->left_child;
        if (!base || !base->type || base->type->kind != TY_ARRAY) {
            return false;
        }
        AffAtom at;
        at.kind = AFF_LEN;
        if (base->kind == ND_LVAR) {
            at.global = false;
            at.off = base->offset;
            at.name = NULL;
            at.nlen = 0;
        } else if (base->kind == ND_GVAR) {
            at.global = true;
            at.off = 0;
            at.name = base->name;
            at.nlen = base->len;
        } else {
            return false;
        }
        aff_const(out, 0);
        return aff_add_term(out, &at, 1);
    }
    case ND_BINOP: {
        if (e->op.binop == OP_ADD || e->op.binop == OP_SUB) {
            AffForm l, r;
            if (!aff_form_of_expr(e->left_child, &l)
                    || !aff_form_of_expr(e->right_child, &r)) {
                return false;
            }
            return aff_combine(out, &l, &r, e->op.binop == OP_ADD ? 1 : -1);
        }
        if (e->op.binop == OP_MUL) {
            // 定数倍だけを扱う
            AffForm l, r;
            if (!aff_form_of_expr(e->left_child, &l)
                    || !aff_form_of_expr(e->right_child, &r)) {
                return false;
            }
            if (l.n == 0 && l.c >= -4096 && l.c <= 4096) {
                *out = r;
                return aff_scale(out, l.c);
            }
            if (r.n == 0 && r.c >= -4096 && r.c <= 4096) {
                *out = l;
                return aff_scale(out, r.c);
            }
            return false;
        }
        return false;
    }
    case ND_COPY:
    case ND_WIDEN:
    case ND_TOINT:
        return aff_form_of_expr(e->left_child, out);
    default:
        return false;
    }
}

// ---- 範囲ループの特殊化（step 109）の部品 ----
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

// (incl == 1 && cur == end) の式木。使う箇所ごとに新しい木を
// 作る（同じ部分木を2箇所へ置くと後段の走査が二重に辿るため）
static Node* rl_tail_node(int cur_off, int end_off, int incl_off, Token* tok) {
    Node* incl_eq = rl_bin_node(OP_EQ,
        rl_slot_node(incl_off, &ty_int, tok), rl_num_node(1, tok),
        bool_type(), tok);
    Node* cur_eq = rl_bin_node(OP_EQ,
        rl_slot_node(cur_off, &ty_int, tok), rl_slot_node(end_off, &ty_int, tok),
        bool_type(), tok);
    return rl_bin_node(OP_AND, incl_eq, cur_eq, bool_type(), tok);
}

// 範囲ループの特殊化（step 109）: 検査済みの ND_FOR（本体・else 節
// は検査済み、break の書き換えも済み）を、カウンタだけの
// ND_BLOCK へ書き換える。Range は RangeIter の __has_next__ /
// __next__ を文へ写し、整数は 0 から回数式の値の直前まで反復する。
static void build_range_loop(Node* node, Type* iterable, Class* klass) {
    Token* tok = node->tok;
    bool is_range = iterable->kind == TY_CLASS;
    // 値域証明（step 115）のメタデータを、反復対象の式がまだ
    // node->init にあるうちに採取する。カウンタ形は lo = 0 /
    // hi = 個数式。範囲形は `lo..hi` の構築呼び出し（Range の
    // __init__ への ND_FUNCALL）から引数が直接取れる場合だけ。
    // ループ変数がローカル / グローバルでない場合や、端の式が
    // affine 形式に直せない場合は記録しない（証明の対象外）
    AffForm md_lo, md_hi;
    bool md_incl = false;
    bool md_ok = false;
    Node* md_var = node->left_child;
    if (md_var && (md_var->kind == ND_LVAR || md_var->kind == ND_GVAR)) {
        if (!is_range) {
            aff_const(&md_lo, 0);
            md_incl = false;
            md_ok = aff_form_of_expr(node->init, &md_hi);
        } else if (node->init && node->init->kind == ND_FUNCALL
                && node->init->klass && node->init->klass->len == 5
                && !memcmp(node->init->klass->name, "Range", 5)) {
            Node* a0 = node->init->args;
            Node* a1 = a0 ? a0->next : NULL;
            Node* a2 = a1 ? a1->next : NULL;
            long incl_val;
            if (a0 && a1 && a2 && !a2->next
                    && aff_form_of_expr(a0, &md_lo)
                    && aff_form_of_expr(a1, &md_hi)
                    && const_int_value(a2, &incl_val)) {
                md_incl = incl_val != 0;
                md_ok = true;
            }
        }
    }
    int obj_off = 0;
    if (is_range) {
        obj_off = tc_temp_slot();
        local_types[layout_frame_slot_index(obj_off)] = iterable;
    }
    int cur_off = tc_temp_slot();
    int end_off = tc_temp_slot();
    local_types[layout_frame_slot_index(cur_off)] = &ty_int;
    local_types[layout_frame_slot_index(end_off)] = &ty_int;
    int step_off = 0;
    int incl_off = 0;
    int fin_off = 0;
    if (is_range) {
        step_off = tc_temp_slot();
        incl_off = tc_temp_slot();
        fin_off = tc_temp_slot();
        local_types[layout_frame_slot_index(step_off)] = &ty_int;
        local_types[layout_frame_slot_index(incl_off)] = &ty_int;
        local_types[layout_frame_slot_index(fin_off)] = &ty_int;
    }

    // ---- 開始前の準備（端はここで1回だけ評価・読み取りする） ----
    Node* setup_head = NULL;
    Node* setup_tail = NULL;
    // ponytail: 文の連鎖を末尾へつなぐ小作業が何度も要るので、局所
    // マクロで済ませる
#define RL_CHAIN(stmt) do { \
        Node* rl_s = (stmt); \
        if (setup_tail) { setup_tail->next = rl_s; } else { setup_head = rl_s; } \
        setup_tail = rl_s; \
    } while (0)
    if (is_range) {
        RL_CHAIN(rl_assign_node(rl_slot_node(obj_off, iterable, tok), node->init, tok));
        RL_CHAIN(rl_assign_node(rl_slot_node(cur_off, &ty_int, tok),
            rl_field_node(obj_off, iterable, klass, "lo", tok), tok));
        RL_CHAIN(rl_assign_node(rl_slot_node(end_off, &ty_int, tok),
            rl_field_node(obj_off, iterable, klass, "hi", tok), tok));
        RL_CHAIN(rl_assign_node(rl_slot_node(incl_off, &ty_int, tok),
            rl_field_node(obj_off, iterable, klass, "incl", tok), tok));
        RL_CHAIN(rl_assign_node(rl_slot_node(step_off, &ty_int, tok),
            rl_num_node(1, tok), tok));
        // lo > hi なら下降（step = -1）。`>` は OP_LT の左右入れ替え
        Node* down_if = create_node(ND_IF);
        down_if->tok = tok;
        down_if->cond = rl_bin_node(OP_LT,
            rl_field_node(obj_off, iterable, klass, "hi", tok),
            rl_field_node(obj_off, iterable, klass, "lo", tok),
            bool_type(), tok);
        down_if->then = rl_block_node(rl_assign_node(
            rl_slot_node(step_off, &ty_int, tok), rl_num_node(-1, tok), tok), tok);
        RL_CHAIN(down_if);
        RL_CHAIN(rl_assign_node(rl_slot_node(fin_off, &ty_int, tok),
            rl_num_node(0, tok), tok));
    } else {
        RL_CHAIN(rl_assign_node(rl_slot_node(end_off, &ty_int, tok), node->init, tok));
        RL_CHAIN(rl_assign_node(rl_slot_node(cur_off, &ty_int, tok),
            rl_num_node(0, tok), tok));
    }
#undef RL_CHAIN

    Node* up_var = rl_assign_node(rl_var_target(node->left_child, tok),
        rl_slot_node(cur_off, &ty_int, tok), tok);
    up_var->bind_real = true;
    Node* up_incr = rl_assign_node(rl_slot_node(cur_off, &ty_int, tok),
        rl_bin_node(OP_ADD, rl_slot_node(cur_off, &ty_int, tok),
            rl_num_node(1, tok), &ty_int, tok), tok);
    up_var->next = up_incr;

    Node* cond;
    Node* advance;
    if (is_range) {
        // ---- 継続条件（__has_next__ の移植） ----
        // fin == 0 && ((step > 0 && (cur < end || (incl == 1 && cur == end)))
        //           || (step <= 0 && (cur > end || (incl == 1 && cur == end))))
        Node* up_branch = rl_bin_node(OP_AND,
            rl_bin_node(OP_LT, rl_num_node(0, tok),
                rl_slot_node(step_off, &ty_int, tok), bool_type(), tok),
            rl_bin_node(OP_OR,
                rl_bin_node(OP_LT, rl_slot_node(cur_off, &ty_int, tok),
                    rl_slot_node(end_off, &ty_int, tok), bool_type(), tok),
                rl_tail_node(cur_off, end_off, incl_off, tok),
                bool_type(), tok),
            bool_type(), tok);
        Node* down_branch = rl_bin_node(OP_AND,
            rl_bin_node(OP_LE, rl_slot_node(step_off, &ty_int, tok),
                rl_num_node(0, tok), bool_type(), tok),
            rl_bin_node(OP_OR,
                rl_bin_node(OP_LT, rl_slot_node(end_off, &ty_int, tok),
                    rl_slot_node(cur_off, &ty_int, tok), bool_type(), tok),
                rl_tail_node(cur_off, end_off, incl_off, tok),
                bool_type(), tok),
            bool_type(), tok);
        cond = rl_bin_node(OP_AND,
            rl_bin_node(OP_EQ, rl_slot_node(fin_off, &ty_int, tok),
                rl_num_node(0, tok), bool_type(), tok),
            rl_bin_node(OP_OR, up_branch, down_branch, bool_type(), tok),
            bool_type(), tok);

        // ---- 進み方（__next__ の移植。本体の先頭でループ変数を
        // 束縛し直す） ----
        // step > 0: var = cur; cur = cur + 1; if (incl == 1 && var == end) { fin = 1; }
        Node* up_fin = create_node(ND_IF);
        up_fin->tok = tok;
        up_fin->cond = rl_bin_node(OP_AND,
            rl_bin_node(OP_EQ, rl_slot_node(incl_off, &ty_int, tok),
                rl_num_node(1, tok), bool_type(), tok),
            rl_bin_node(OP_EQ, rl_var_target(node->left_child, tok),
                rl_slot_node(end_off, &ty_int, tok), bool_type(), tok),
            bool_type(), tok);
        up_fin->then = rl_block_node(rl_assign_node(
            rl_slot_node(fin_off, &ty_int, tok), rl_num_node(1, tok), tok), tok);
        up_incr->next = up_fin;
        // step < 0 かつ incl: var = cur; cur = cur - 1; if (var == end) { fin = 1; }
        Node* dn_var = rl_assign_node(rl_var_target(node->left_child, tok),
            rl_slot_node(cur_off, &ty_int, tok), tok);
        dn_var->bind_real = true;
        Node* dn_decr = rl_assign_node(rl_slot_node(cur_off, &ty_int, tok),
            rl_bin_node(OP_SUB, rl_slot_node(cur_off, &ty_int, tok),
                rl_num_node(1, tok), &ty_int, tok), tok);
        Node* dn_fin = create_node(ND_IF);
        dn_fin->tok = tok;
        dn_fin->cond = rl_bin_node(OP_EQ, rl_var_target(node->left_child, tok),
            rl_slot_node(end_off, &ty_int, tok), bool_type(), tok);
        dn_fin->then = rl_block_node(rl_assign_node(
            rl_slot_node(fin_off, &ty_int, tok), rl_num_node(1, tok), tok), tok);
        dn_var->next = dn_decr;
        dn_decr->next = dn_fin;
        Node* dn_block = rl_block_node(dn_var, tok);
        // step < 0 かつ incl でない: cur = cur - 1; var = cur;
        Node* ex_decr = rl_assign_node(rl_slot_node(cur_off, &ty_int, tok),
            rl_bin_node(OP_SUB, rl_slot_node(cur_off, &ty_int, tok),
                rl_num_node(1, tok), &ty_int, tok), tok);
        Node* ex_var = rl_assign_node(rl_var_target(node->left_child, tok),
            rl_slot_node(cur_off, &ty_int, tok), tok);
        ex_var->bind_real = true;
        ex_decr->next = ex_var;
        Node* ex_block = rl_block_node(ex_decr, tok);
        // 分岐の木: if (step > 0) { up } else if (incl == 1) { dn } else { ex }
        Node* adv_else = create_node(ND_IF);
        adv_else->tok = tok;
        adv_else->cond = rl_bin_node(OP_EQ, rl_slot_node(incl_off, &ty_int, tok),
            rl_num_node(1, tok), bool_type(), tok);
        adv_else->then = dn_block;
        adv_else->els = ex_block;
        advance = create_node(ND_IF);
        advance->tok = tok;
        advance->cond = rl_bin_node(OP_LT, rl_num_node(0, tok),
            rl_slot_node(step_off, &ty_int, tok), bool_type(), tok);
        advance->then = rl_block_node(up_var, tok);
        advance->els = adv_else;
    } else {
        // 整数反復は 0 から end 未満まで昇順に進む。
        cond = rl_bin_node(OP_LT, rl_slot_node(cur_off, &ty_int, tok),
            rl_slot_node(end_off, &ty_int, tok), bool_type(), tok);
        advance = rl_block_node(up_var, tok);
    }

    // 値域証明が合成文を飛ばせるように、束縛と更新を先頭の1文にまとめる。
    Node* loop_body = rl_block_node(advance, tok);
    advance->next = node->then;
    Node* loop = create_node(ND_WHILE);
    loop->cond = cond;
    loop->then = loop_body;
    loop->tok = tok;
    loop->complexity_iter_off = is_range ? obj_off : end_off;
    loop->complexity_cursor_off = cur_off;
    if (md_ok) {
        // 値域証明（step 115）のメタデータを while へ残す
        loop->rl_proof = true;
        loop->rl_var_global = md_var->kind == ND_GVAR;
        loop->rl_var_off = md_var->offset;
        loop->rl_var_name = md_var->name;
        loop->rl_var_nlen = md_var->len;
        loop->rl_lo = md_lo;
        loop->rl_hi = md_hi;
        loop->rl_incl = md_incl;
        loop->rl_counter = !is_range;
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
        setup_tail->next = loop;
        loop->next = if_node;
        node->body = flag_init;
    } else {
        setup_tail->next = loop;
        node->body = setup_head;
    }
    // 本体と else 節は連鎖の中へ移したので元のフィールドから
    // 切り離す（借用・プロトコル経路と同じ不変条件）
    node->then = NULL;
    node->els = NULL;
}

// ---- `.enum` 糖衣（step 159） ----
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
        for (Function* fn = functions; fn && !has_member; fn = fn->next) {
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
            || (elem->kind == TY_CLASS && pos_dim(elem->klass) > 0)) {
        return;
    }
    error_node(node, "型`%s`の要素は分解できません（分解できるのは`Pos2` / `Pos3`、タプルと配列だけです）", type_text(elem));
}

static Type* check_for_rest(Node* node, Type* iterable) {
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

    // 共有インスタンスの書き戻しガード（step 104。2026-11-29 先輩
    // 決定「書き戻しのときだけコピーを差し込む」）: 文字列リテラルと
    // `s[i]` の1文字 str は共有インスタンスなので、本体にループ
    // 変数への代入（__set_current__ による書き戻し）があると、共有先
    // まで書き換わってしまう。書き戻しがある場合だけ、反復を始める
    // 前に私物の複製へ差し替える:
    //   - 反復対象が実在の格納場所（変数・グローバル・捕捉・
    //     フィールド・添え字）なら、その場所自体を複製で付け替える。
    //     書き戻しは付け替え後の複製へ届くので、機能は従来どおり
    //     働く。場所の動的部分（コンテナ・添え字）は一時スロットへ
    //     1回だけ評価する（複合代入の退避と同じ方式）
    //   - それ以外の式（リテラル・`s[i]`・呼び出し結果・連結
    //     など）は、式自体を __copy_str で包む
    // 書き戻しの無い反復には何もしない（読み取りはゼロコピーの
    // まま）。差し込む文（pre_stmts）は ND_BLOCK 化の際に get_iter
    // の前へつなぐ
    // 既知の制限: 反復対象が外側の借用ループ（配列）のループ変数
    // そのものの場合、付け替えはその変数のスロットへ入るが、外側の
    // 書き戻しの要否は本体の検査前に決まるため、外側の配列へは
    // 伝わらない（本体の中では付け替え後の値が見える。共有が壊れる
    // ことはない）
    Node* pre_stmts = NULL;
    if (protocol_ok && set_current_fn && is_str_type(iterable)
            && (node->left_child->kind == ND_LVAR || node->left_child->kind == ND_GVAR)
            && (find_var_assign(node->then, node->left_child)
                || loop_unpack_leaf_assign(node))) {
        Function* copy_fn = find_callable(NULL, "__copy_str", 10);
        if (copy_fn && is_assignable_place(node->init)) {
            Node* place = node->init;
            Node* rebind = create_node(ND_ASSIGN);
            rebind->tok = place->tok;
            rebind->type = iterable;
            if (place->kind == ND_MEMBER || place->kind == ND_INDEX) {
                Node* cap = make_capture_assign(node->place_offset, place->left_child);
                Node* tail = cap;
                if (place->kind == ND_INDEX) {
                    Node* cap2 = make_capture_assign(layout_next_frame_offset(node->place_offset), place->right_child);
                    tail->next = cap2;
                    tail = cap2;
                }
                rebind->left_child = place_via_slots(node, place);
                rebind->right_child = make_copy_str_call(place_via_slots(node, place), iterable, copy_fn);
                tail->next = rebind;
                node->init = place_via_slots(node, place);
                pre_stmts = cap;
            } else {
                // 変数そのものが場所: 動的部分は無いので、そのまま
                // 付け替える。反復対象の読み取りは元のノードを使う
                rebind->left_child = dup_place(place, NULL, NULL);
                rebind->right_child = make_copy_str_call(dup_place(place, NULL, NULL), iterable, copy_fn);
                pre_stmts = rebind;
            }
        } else if (copy_fn) {
            node->init = make_copy_str_call(node->init, iterable, copy_fn);
        }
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
    // ループ変数が所有する本物の束縛（step 101。借用モードでは
    // このノード自体が使われない）
    set_var->bind_real = true;

    Node* loop_body = create_node(ND_BLOCK);
    loop_body->body = set_var;

    Node* loop = create_node(ND_WHILE);
    loop->cond = make_mcall(iter_slot_node(node), iklass, has_next_fn, "__has_next__", 12);
    loop->then = loop_body;

    Node* var = node->left_child;
    if (var->kind == ND_LVAR) {
        Type* recorded = local_types[layout_frame_slot_index(var->offset)];
        check_assign_type(var, recorded, elem);
        if (!recorded && elem->kind != TY_UNKNOWN) {
            local_types[layout_frame_slot_index(var->offset)] = elem;
        }
        var->type = local_types[layout_frame_slot_index(var->offset)];
    } else if (var->kind == ND_GVAR) {
        Type* recorded = find_global_type(var);
        check_assign_type(var, recorded, elem);
        if (recorded->kind == TY_UNKNOWN) {
            record_global_type(var, elem);
        }
        var->type = find_global_type(var);
    }
    // 配列ループの特殊化（step 98 の借用モードを step 110 で全ての
    // 根へ拡張）: 対象が静的に配列なら、プロトコル経由ではなく、
    // 捕捉した配列を添え字で反復する
    //   arr = 対象; idx = 0;
    //   while (idx < arr.len) { var = arr[idx]; idx = idx + 1; 本体 }
    // ループ変数への代入は step 58 と同じ出口（本体の末尾と、この
    // ループ宛の break / continue の直前）で arr[idx - 1] へ書き戻す。
    // 要素の束縛はコピーしないので、要素が配列なら要素経由の書き換え
    // （row[0] = 9 など）も捕捉した配列へ届く。
    // 長さの扱いは捕捉の形で従来の意味論に合わせる: 元の配列を
    // 捕捉する形（借用形）は step 98 以来 arr.len を毎周読む（本体が
    // 対象へ append して容量に余りがあれば反復が伸びる。test_array
    // の t054 がこの意味論を固定している）。複製を捕捉する形は、
    // プロトコル経路のスナップショットと同じく長さが変わりようが
    // ないため、開始時点の長さを隠しスロットへ固定する
    // 対象の捕捉の仕方で2形ある:
    //   - 実在の場所（借用可能な根）で読み取り専用借用でもない場合:
    //     元の配列そのものを捕捉する（step 98 の借用モード）
    //   - それ以外（一時値・捕捉変数・デリファレンス・プロパティ・
    //     読み取り専用借用の根）: プロトコル経路のスナップショット
    //     と同じく、開始時点の複製を隠しスロットへ捕捉し、その要素
    //     を借用する。書き換えは複製へ届いてループ内では観測できる
    //     が、複製そのものは外から見えないため元の対象へは伝播しな
    //     い（step 106 で読み取り専用借用の根を借用モードから外し
    //     た理由＝呼び出し側の配列へ書き換えが届くことも、複製を
    //     介するので起きない）
    bool borrow = protocol_ok && iterable->kind == TY_ARRAY;
    if (borrow) {
        bool capture_copy = !(is_borrowable_place(node->init)
                && place_borrow_kind(node->init) != BORROW_RO);
        // 複製形で長さを固定するための隠しスロット（step 109 の
        // tc_temp_slot と同じ）。借用形では使わない（割り当てると
        // フレームの形が従来と変わってしまう）
        int len_off = capture_copy ? tc_temp_slot() : 0;
        if (capture_copy) {
            local_types[layout_frame_slot_index(len_off)] = &ty_int;
        }
        // Drop（step 101）: ループ変数は要素の借用であり所有でない
        // ことを記録する（ドロップと return の所有移転から外すため）
        if (var->kind == ND_LVAR) {
            mark_borrow_local(current_fn, var->offset);
        } else if (var->kind == ND_GVAR) {
            mark_borrow_global(var->name, var->len);
        }
        // 書き戻し文が check_node（本体）で check_assign を通るとき、
        // 左辺の添え字が配列として解決できるよう、借用スロットの型を
        // 先に記録しておく
        local_types[layout_frame_slot_index(node->offset)] = iterable;
        local_types[layout_frame_slot_index(node->idx_offset)] = &ty_int;
        if (node->unpack_stmt) {
            // ループ分解の葉への代入は、再構成した要素の書き戻しで
            // 戻す（step 160）
            LoopUnpackWb wb;
            if (loop_unpack_wb_prepare(&wb, node, elem)) {
                wrap_loop_exits_maker(node->then,
                        make_loop_unpack_wb_array, &wb, 0, NULL);
                append_loop_body_tail(node,
                        make_loop_unpack_wb_array(&wb));
                free(wb.pos);
            }
        } else if (var->kind == ND_LVAR || var->kind == ND_GVAR) {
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
        Node* arr_assign = create_node(ND_ASSIGN);
        arr_assign->left_child = borrow_slot_node(node, node->offset);
        // 複製を捕捉する形では、束縛の原則どおり bind_copy で包む
        // （フレッシュな式なら包まれず、その値そのものがスナップ
        // ショットになる。所有はループの隠しスロットへ移るため、
        // プロトコル経路の複製と観測できる差は無い）
        arr_assign->right_child = capture_copy
            ? bind_copy(node->init, iterable) : node->init;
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
        // 数える内部変数のため範囲確認は混ぜない（step 114）
        elem_read->idx_trusted = true;
        elem_read->tok = node->tok;
        elem_read->type = elem;
        set_var->right_child = elem_read;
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
            // 借用形: step 98 以来の意味論どおり、捕捉したブロックの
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
        // Drop（step 101）: 反復対象の根をループへ記録する。後段解析は
        // このループの本体の中では根に対するドロップを付けない
        // （反復は開始時点のブロックを読み続けるため、付け替え・要素
        // の上書き・append の成長でそのブロックを解放すると壊れる）
        {
            Node* root = node->init;
            while (root->kind == ND_INDEX
                    || (root->kind == ND_MEMBER && !root->func)) {
                root = root->left_child;
            }
            if (root->kind == ND_LVAR) {
                loop->pin_off = root->offset;
            } else if (root->kind == ND_GVAR) {
                loop->pin_global = true;
                loop->pin_name = root->name;
                loop->pin_len = root->len;
            }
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
    // 文字列ループの特殊化（step 110）: 対象が静的に str なら、
    // StrIter の生成と毎周の __has_next__ / __next__ 呼び出しでは
    // なく、捕捉した文字列の _chars を添え字で反復する
    //   __ensure_char_strs();
    //   s = 対象; chars = s._chars; len = chars.len; idx = 0;
    //   while (idx < len) { var = __char_strs[chars[idx]]; idx = idx + 1; 本体 }
    // 要素の読みは str.__getitem__ の本体そのまま（共有キャッシュ
    // 経由の1文字 str。コピーなし）。長さは開始時点で固定する
    // （StrIter.__has_next__ は対象の len を毎周読むが、文字列の
    // 長さを本体から変える手段は _chars の直接操作しかなく、それ
    // は step 104 以来「触った場合の意味は保証しない」対象）。
    // ループ変数への代入の書き戻しは step 58 と同じ出口（本体の
    // 末尾と break / continue の直前。return では戻さない）で、
    // __set_current__ の意味論を chars への直接書き込みで実現する
    // （make_str_writeback）。書き戻しがある場合の共有ガード
    // （step 104）は前段で適用済みで、pre_stmts と付け替え済みの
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
            int chars_off = tc_temp_slot();
            int len_off = tc_temp_slot();
            // 書き戻し文が check_node（本体）を通るときにスロットの
            // 型が引けるよう、先に記録しておく（借用モードと同じ）
            local_types[layout_frame_slot_index(str_off)] = iterable;
            local_types[layout_frame_slot_index(node->idx_offset)] = &ty_int;
            local_types[layout_frame_slot_index(chars_off)] = chars_field->type;
            local_types[layout_frame_slot_index(len_off)] = &ty_int;
            if (node->unpack_stmt) {
                // `.enum` 分解形の要素の葉への代入は、単独形と同じ
                // 文字の書き戻しで戻す（step 160）。要素の葉が
                // グループや `_` の形は分解自体がエラーになるため
                // ここでは扱わない
                Node* leaf = loop_unpack_elem_target(node);
                if (leaf && leaf->kind != ND_TGROUP
                        && !is_discard_target(leaf)
                        && find_var_assign(loop_unpack_user_body(node), leaf)) {
                    StrWb wb = { node, chars_off, leaf };
                    wrap_loop_exits_maker(node->then, make_str_wb, &wb,
                            0, NULL);
                    append_loop_body_tail(node,
                            make_str_writeback(node, chars_off, leaf));
                }
            } else if (var->kind == ND_LVAR || var->kind == ND_GVAR) {
                Node* assign = find_var_assign(node->then, var);
                if (assign) {
                    wrap_loop_exits_str(node->then, node, chars_off, 0, NULL);
                    Node* tail = node->then;
                    while (tail->next) {
                        tail = tail->next;
                    }
                    tail->next = make_str_writeback(node, chars_off, var);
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
            str_assign->right_child = node->init;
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
            // （step 114）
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
            // 混ぜない（step 114）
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
    // ループ変数への代入があれば、その結果を現在の要素へ書き戻す（step 58）。
    // 書き戻しはイテレータの任意メソッド __set_current__ で行い、本体の末尾と、
    // このループ宛の break / continue の直前に呼び出しを差し込む。
    // ponytail: return で抜ける場合は書き戻さない（要素はもう使われない）
    if (protocol_ok && node->unpack_stmt) {
        // ループ分解の葉への代入（step 160）: 単独形と同じく、
        // __set_current__ が無ければエラー、あれば再構成した要素を
        // 隠し要素変数へ入れてから書き戻す
        Node* assign = loop_unpack_leaf_assign(node);
        if (assign && !set_current_fn) {
            error_node(assign, "`%s`型の反復ではループ変数への代入は要素に書き戻されないため、代入できません", type_text(iterable));
        } else if (assign) {
            local_types[layout_frame_slot_index(node->offset)] = iter_fn->return_type;
            LoopUnpackWb wb;
            if (loop_unpack_wb_prepare(&wb, node, elem)) {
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
        } else if (assign) {
            local_types[layout_frame_slot_index(node->offset)] = iter_fn->return_type;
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
    // 範囲ループの特殊化（step 109）: 反復対象が静的に int / Range
    // なら、RangeIter の生成と毎周のメソッド呼び出しではなく、
    // カウンタだけのループへ落とす。ループ変数への代入の検査は
    // 上の書き戻し検査で済んでいる（RangeIter には __set_current__
    // が無いため、対象の形では書き戻しの差し込みは起きない）
    if (iterable->kind == TY_INT
            || (iterable->kind == TY_CLASS && klass && klass->len == 5
                && !memcmp(klass->name, "Range", 5))) {
        build_range_loop(node, iterable, klass);
        return &ty_unknown;
    }
    node->kind = ND_BLOCK;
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

// for 文の入口。`.enum` 糖衣（step 159）の判定と書き換えをここで
// 行い、本体・特殊化は check_for_rest に任せる。添字カウンタの
// 初期化は、書き換え後の文の連鎖の先頭へ差し込む（借用・文字列・
// 範囲・プロトコルのどの経路でも、ループより前に1回だけ動く。
// 増分は本体の先頭で分解・束縛の直後に置くため、continue /
// break で添字がずれることはない）
static Type* check_for(Node* node) {
    Type* iterable;
    bool is_enum = strip_enum_sugar(node, &iterable);
    int counter_off = 0;
    if (is_enum) {
        counter_off = tc_temp_slot();
        local_types[layout_frame_slot_index(counter_off)] = &ty_int;
        if (node->unpack_stmt) {
            enum_rewrite_unpack(node, counter_off);
            Node* incr = enum_counter_incr(counter_off, node->tok);
            incr->next = node->unpack_stmt->next;
            node->unpack_stmt->next = incr;
        } else {
            enum_rewrite_single(node, counter_off);
        }
    }
    // ループ分解の葉は借用（step 160）
    mark_loop_unpack_leaves(node);
    Type* result = check_for_rest(node, iterable);
    if (is_enum && node->kind == ND_BLOCK && node->body) {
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

// 内包表記（step 95）: for 文と同じ部品で ND_BLOCK へ書き換える。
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
// イテレータを内包表記側で解放してよいか（step 134、修正ラウンド
// で出自ベースへ変更）。判定はイテレータの型ではなく、解決された
// __iter__ の定義元（Function.from_prelude）で決める。prelude の
// __iter__ は全て新しいイテレータを構築して返すため、その結果は
// 呼び出し側（内包表記の書き換え）が単独で所有する。ユーザー定義
// の __iter__ は、自分自身やフィールドに保持した共有イテレータを
// 返すことがありうる。その場合に戻り値の型だけを見て解放すると、
// 共有物を壊す use-after-free になる（初版は型で判定していて、
// 共有 RangeIter を返すユーザー定義 __iter__ で実際に踏んだ）。
// ユーザー定義 __iter__ 経由は戻り値の型によらず解放しない

static Type* check_comprehension(Node* node, Type* expected) {
    // `.enum` 糖衣（step 159）は for 文と同じ判定で剥がす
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
    // ループ分解の葉は借用（step 160。内包表記では要素の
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
        local_types[layout_frame_slot_index(counter_off)] = &ty_int;
    }
    if (node->unpack_stmt) {
        // 分解形: var は隠し要素変数。分解代入を検査して葉の型を
        // 記録する（`.enum` なら「添字と要素」への束縛へ書き換え）
        if (elem->kind != TY_UNKNOWN) {
            local_types[layout_frame_slot_index(var->offset)] = elem;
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
            local_types[layout_frame_slot_index(hidden_off)] = elem;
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
            local_types[layout_frame_slot_index(var->offset)] = elem;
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
        free(leaf_copies);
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
    Type* result_t = array_type(elem_t);
    local_types[layout_frame_slot_index((int)node->val)] = result_t;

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

    Node* get_iter = create_node(ND_ASSIGN);
    get_iter->left_child = iter_slot_node(node);
    get_iter->right_child = make_mcall(node->init, klass, iter_fn, "__iter__", 8);

    Node* set_var = create_node(ND_ASSIGN);
    set_var->left_child = var;
    set_var->right_child = make_mcall(iter_slot_node(node), iklass, next_fn, "__next__", 8);
    set_var->right_child->type = elem;
    set_var->type = elem;

    Node* append = create_node(ND_APPEND);
    Node* append_target = create_node(ND_LVAR);
    append_target->offset = (int)node->val;
    append_target->type = result_t;
    append_target->tok = node->tok;
    append->left_child = append_target;
    // 束縛コピー（step 96）: 通常の append と同じく、追加する値が
    // 配列なら受け側と独立な複製を追加する（check_append と同じ
    // 扱い）。step 134 で結果の消費側コピーをムーブへ変えたため、
    // この複製が要素の単独所有を担う。フレッシュな生成子は
    // bind_copy がそのまま通す
    append->args = bind_copy(node->right_child, elem_t);
    append->tok = node->tok;
    // 蓄積スロットは作られたばかりの配列を単独で所有し、アドレスが
    // 外へ出ることもないため、成長時の古いブロックは解放してよい
    // （step 101）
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
    if (prefix) {
        // 分解・束縛（と添字の増分）は条件・要素式の評価より前に
        // 毎周実行する
        set_var->next = prefix;
        prefix_tail->next = stmt;
    } else {
        set_var->next = stmt;
    }

    Node* loop = create_node(ND_WHILE);
    loop->cond = make_mcall(iter_slot_node(node), iklass, has_next_fn, "__has_next__", 12);
    loop->then = loop_body;
    loop->tok = node->tok;

    Node* read_result = create_node(ND_LVAR);
    read_result->offset = (int)node->val;
    read_result->type = result_t;
    read_result->tok = node->tok;
    // step 134: 蓄積スロットの配列はこの読み取りが唯一の所有者に
    // なる。ムーブ読み取りにして、読み取り直後にスロットを 0 に
    // する（残ったポインタが二重解放・再読み取りされるのを防ぐ）。
    // 受け手側の所有扱いは comp_block の印が担う
    read_result->move_read = true;
    read_result->transfer_kind = TRANSFER_OWNERSHIP;

    node->kind = ND_BLOCK;
    node->comp_block = true;
    // step 134: __iter__ が prelude 定義なら、返されたイテレータ
    // はこのブロックだけが所有するため、ブロックの終了ドロップで
    // 解放する（ArrayIter の場合はフィールドのスナップショット
    // 配列ごと解放される）。結果の配列はイテレータとは別の物な
    // ので、値の読み取り後に解放されても影響しない（gen_rax_block
    // が値を退避してからスコープドロップを出す）。ユーザー定義
    // __iter__ の結果は共有物の可能性があるため解放しない
    if (iter_fn->from_prelude) {
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = (int)node->offset;
        dv->type = iter_fn->return_type;
        dv->next = node->scope_drops;
        node->scope_drops = dv;
    }
    if (prefix) {
        // 分解形・`.enum` 形（step 159）: 隠し要素変数の最終周の
        // 値をブロック終了時に解放する。葉は借用（step 160）で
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
            if (off <= 0 || layout_frame_slot_index(off) >= 1024) {
                continue;
            }
            bool dup = false;
            for (int j = 0; j < i; j++) {
                if (drop_slots[j]->offset == off) {
                    dup = true;
                    break;
                }
            }
            Type* t = local_types[layout_frame_slot_index(off)];
            if (dup || !t || (t->kind != TY_ARRAY && t->kind != TY_TUPLE) || tuple_inline_eligible(t)) {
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
    get_iter->next = loop;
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

// 束縛対象（配列型の変数）の古い値を退避・解放する代入の列を作る
// （step 101 残件の合成を、平坦な複数代入と step 156 の分解代入で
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
                || !t->type || (t->type->kind != TY_ARRAY && t->type->kind != TY_TUPLE)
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
        // 退避スロットと解放ノードに対象の型を持たせる（step 157:
        // タプル型。step 157 修正: 要素にタプルを含む配列型も、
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
        local_types[layout_frame_slot_index(layout_frame_offset_after(node->offset, i))] = vt;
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
        // 対象位置の `_` は捨て葉（step 156 の Luna レビュー裁定）:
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
        // Drop（step 101）: 一時スロットが対象の現在の値を別名で
        // 持つため、この束縛では付け替えドロップをしない。古い値の
        // 解放は下の退避＋事後解放が担う
        a->multi_bind = true;
        // ループ分解の葉（step 160）は単独ループ変数と同じ借用で、
        // 要素の成分をコピーせずそのまま借りる
        if (node->loop_unpack) {
            a->no_bind_copy = true;
        }
        check_node(a);
        binds[i] = a;
    }
    // Drop（step 101 残件）: 配列型の変数対象については、束縛の前に
    // 現在の値（ポインタ）を隠しスロットへ退避し、束縛が全部終わって
    // から退避した値を解放する。束縛はコピーで行われるため、古い値
    // そのものが新しい束縛に取り込まれることはなく（読み取られる
    // だけ）、束縛完了時点で退避した値はどこからも参照されていない。
    // 退避は右辺の評価（一時置き場への退避）が済んだ後なので、右辺の
    // 評価順は乱さない。同じ変数が対象に2回現れる場合は退避を1つに
    // まとめ、二重解放を避ける。解放の可否は後段解析が multi_free の
    // 印を見て、通常の付け替えドロップと同じ条件で判定する。添え字・
    // フィールド対象は、束縛前にアドレスを評価すると評価順が変わる
    // ため対象にしない（従来どおり漏れる）
    Node* saves = NULL;
    Node* frees = NULL;
    // ループ分解の葉は借用で、古い葉の値は容器の成分そのもの
    // （または前周の再束縛値）なので、退避・解放はしない
    // （step 160。単独ループ変数の付け替えと同じ扱い）
    if (node->save_offset != 0 && !node->loop_unpack) {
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

// ---- 分解代入（step 156） ----
// 対象は木（葉＝従来の代入先、ND_TGROUP＝括弧グループ）で、値との
// 対応付けは再帰的に行う:
//   - 値の個数 ＝ その階層の対象の個数なら一対一に対応させ、
//     グループには対応する値を再帰的に分解する
//   - 値が1個で対象が2個以上なら、その1個をその階層へ分解する
// 分解できるのは Pos2 / Pos3 とタプル（step 157。要素数は静的に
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
    // Drop（step 101）: 平坦な形の束縛と同じく、一時置き場が対象の
    // 現在の値を別名で持つため付け替えドロップはしない
    a->multi_bind = true;
    // ループ分解の葉（step 160）は成分をコピーせず借りる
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
    int dim = (vt && vt->kind == TY_CLASS) ? pos_dim(vt->klass) : 0;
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
        // タプル（step 157）: 要素数は静的に決まるため、個数違いは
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
        local_types[layout_frame_slot_index(layout_frame_offset_after(node->offset, i))] = vt;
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
        int dim = (vt && vt->kind == TY_CLASS) ? pos_dim(vt->klass) : 0;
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
    // （step 160。平坦な形と同じ）
    if (u.nbinds > 0 && !node->loop_unpack) {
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
    // 値の検査が終わって初めて対象は初期化済みになる（step 170）。
    // 右辺のラムダが対象自身を捕捉する形は check_lambda で止まる。
    // 書き換えで対象の連鎖が移っている場合に備え、元の対象も辿る
    for (Node* t = node->body; t; t = t->next) {
        tc_mark_assigned_target(t);
    }
    return result;
}

// 脱糖済みの比較を順に検査し、検査済みの式を短絡論理積でつなぐ。
static Type* check_chain(Node* node) {
    // 安全添え字は連鎖比較の被演算子として使えない（step 81）。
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

// f-string（step 93）: 各部品を検査し、str でない部品は print と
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
            // タプル（step 157）はネイティブに文字列化する
            conv = tuple_str_expr(part, pt, part->tok);
        } else if (pt->kind == TY_INF) {
            can_fuse = false;
            // inf 型の値は prelude の __inf_str で文字列化する
            conv = make_inf_str_call(part);
            conv->tok = part->tok;
        } else if (!is_str_type(pt)) {
            if (pt->kind == TY_UNKNOWN) {
                error_node(part, "型が分からない値は f-string に埋め込めません");
                return &ty_unknown;
            }
            Class* klass = class_of(pt);
            Function* method = klass ? find_callable_arity(klass, "__str__", 7, 1) : NULL;
            if (!method) {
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
    bool* before = tc_assigned_snapshot();
    expected_type = expected;
    Type* then_type = check_node(node->then);
    bool* then_assigned = tc_assigned_snapshot();
    tc_assigned_restore(before);
    expected_type = expected;
    Type* else_type = check_node(node->els);
    for (int i = 0; i < 1024; i++) {
        tc_assigned[i] = tc_assigned[i] && then_assigned[i];
    }
    free(then_assigned);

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
        error_node(node, "条件式の分岐の型が一致しません（%s と %s）",
                   type_text(then_type), type_text(else_type));
        return &ty_unknown;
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
    if (then_type->kind == TY_ARRAY || then_type->kind == TY_TUPLE) {
        node->then = bind_copy(node->then, then_type);
        node->els = bind_copy(node->els, else_type);
    }
    return then_type;
}

static Type* check_node(Node* node) {
    if (!node) {
        return &ty_unknown;
    }
    // 期待型は直属のラムダ・配列リテラル・構築（関数呼び出し）だけが
    // 受け取り、それ以外へは漏らさない
    Type* my_expected = NULL;
    if (node->kind == ND_CONDITIONAL || node->kind == ND_LAMBDA || node->kind == ND_ARRAY || node->kind == ND_FUNCALL || node->kind == ND_SLICE || node->kind == ND_FUNCREF || node->kind == ND_COMPREHENSION || node->kind == ND_NEWARRAY || node->kind == ND_TUPLE || node->kind == ND_DICTLIT || node->kind == ND_MEMBER || node->kind == ND_MCALL) {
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
            result = local_types[layout_frame_slot_index(node->offset)];
            if (!result) {
                // 型が付いていない読み取りは、定義済みかを確認する
                // （step 79）。内部スロット（名前なし）と引数
                // （offset が引数の範囲）は対象外
                int slot = layout_frame_slot_index(node->offset);
                bool is_param = current_fn && slot >= 1 && slot <= current_fn->nparams;
                if (node->name && current_fn && !is_param
                        && !def_find_offset(current_local_defs(), node->offset)) {
                    if (def_find(global_defs, node->name, node->len)) {
                        // パース時点では後方のトップレベル代入が見えず
                        // ローカルとして解釈された、定義済みグローバル
                        // の前方参照。グローバル変数として読み直す
                        node->kind = ND_GVAR;
                        result = find_global_type(node);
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
        case ND_ASSIGN:
            result = check_assign(node);
            break;
        case ND_GVAR:
            // どこでも代入されていない名前の読み取りはエラー（step 79）。
            // 合成ノード（名前なし）は対象外
            if (node->name && !def_find(global_defs, node->name, node->len)) {
                error_undef(node);
            }
            result = find_global_type(node);
            break;
        case ND_UNARY: {
            // `&` の対象は左辺値として検査するため、read-through
            // を融合しない（step 127。対象は従来どおり一時コピー
            // の要素として扱う）
            if (node->op.unop == OP_ADDR) {
                tc_read_fusion_suppress++;
            }
            Type* operand = check_node(node->left_child);
            if (node->op.unop == OP_ADDR) {
                tc_read_fusion_suppress--;
            }
            if (node->op.unop == OP_BITNOT) {
                // ビット反転（step 169）は int だけ
                if (operand->kind != TY_INT && operand->kind != TY_UNKNOWN
                        && operand->kind != TY_VAR) {
                    error_node(node, "`~`は`int`にだけ使えますが、`%s`が指定されています", type_text(operand));
                    result = &ty_unknown;
                } else {
                    result = &ty_int;
                }
            } else if (node->op.unop == OP_NOT) {
                // `!` の被演算子は真理値として解釈する（step 79）
                node->left_child = boolify(node->left_child, operand);
                result = bool_type();
            } else if (node->op.unop == OP_ADDR) {
                // `&` の対象は左辺値（変数・要素・フィールド）だけ。
                // それ以外は codegen が内部エラーで落ちていたため、
                // ここで位置つきエラーにする（step 97）。子は検査済み
                // なので、添え字が __getitem__ 呼び出しへ書き換わる
                // クラス（Dict 等）の要素も対象外として弾ける
                Node* target = node->left_child;
                bool lvalue = target->kind == ND_LVAR || target->kind == ND_GVAR
                    || target->kind == ND_CAPVAR || target->kind == ND_INDEX
                    || (target->kind == ND_MEMBER && !target->func)
                    || (target->kind == ND_UNARY && target->op.unop == OP_DEREF);
                if (!lvalue) {
                    error_node(node, "`&`の対象は変数・要素・フィールドでなければなりません");
                }
                // 借用引数（step 106）: 借りた引数とその要素のアドレスは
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
                // `*` の対象はアドレスだけ（step 97）。型不明と型変数は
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
            // タプルの定数添え字（step 157）。型検査の書き換えが
            // 作る検査済みの形なので、確定済みの型をそのまま返す
            result = node->type ? node->type : &ty_unknown;
            break;
        case ND_TCOPY:
        case ND_TBOX: {
            // タプルの束縛コピー（step 157）および箱詰め（step 162）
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
            // になる（step 104）: `x: [char] = [0; n]`
            if (my_expected && my_expected->kind == TY_ARRAY
                    && my_expected->elem && my_expected->elem->kind == TY_CHAR
                    && fill->kind == TY_INT) {
                result = my_expected;
            }
            // 期待型が [inf] で fill が int なら、fill を広げて要素型を
            // inf にする（step 112）: `x: [inf] = [0; n]`
            if (my_expected && my_expected->kind == TY_ARRAY
                    && is_inf_type(my_expected->elem)
                    && fill->kind == TY_INT) {
                node->left_child = widen_to_inf(node->left_child);
                result = my_expected;
            }
            break;
        }
        case ND_COPY:
            // 束縛コピーは束縛地点の検査の最後に挿入されるため、通常は
            // ここへ来ない。再検査の経路でも子の型をそのまま返す
            result = check_node(node->left_child);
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
        case ND_SATOP:
            // 専用ノードは check_binop_rest の書き換えで生まれ、
            // 通常はここへ来ない（ND_POW と同じ）
            result = node->type ? node->type : &ty_inf;
            break;
        case ND_WIDEN:
            // int → inf の変換（step 112）。子は int の前提で検査する
            check_node(node->left_child);
            result = &ty_inf;
            break;
        case ND_TOINT:
            // inf → int の明示変換（step 112）。値はそのまま
            check_node(node->left_child);
            result = &ty_int;
            break;
        case ND_INDEX:
            result = check_index(node);
            break;
        case ND_SLICE:
            // スライスは境界を正規化した `__slice__` 呼び出しへ
            // 書き換わる（step 85）
            result = check_slice(node, my_expected);
            break;
        case ND_FSTR:
            // f-string は `__str__` 変換と str の `+` の連鎖へ
            // 書き換わる（step 93）
            result = check_fstr(node);
            break;
        case ND_SAFEIDX: {
            // 安全添え字の単独形は「全段とも範囲内か」の bool
            // （step 81）。比較の被演算子の形は check_binop が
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
        case ND_LEN:
            check_node(node->left_child);
            result = &ty_int;
            break;
        case ND_UNPACK_LEN:
            // 分解代入の配列長チェック（step 156）: 配列を検査する
            // だけの文。値は使われない
            check_node(node->left_child);
            result = &ty_int;
            break;
        case ND_BLOCK:
            for (Node* cur = node->body; cur; cur = cur->next) {
                check_node(cur);
            }
            // 値を持つ合成ブロック（step 108 / 118 / 119 の書き換え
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
            // 条件は真理値として解釈する（step 79）
            node->cond = boolify(node->cond, node->cond->type);
            // 初期化前捕捉の検査（step 170）: 分岐の中でだけ代入
            // される変数は、合流点では初期化済みにしない。戻らない
            // 腕がある場合は、残りの腕の状態が合流点の状態になる
            bool* pre = tc_assigned_snapshot();
            check_node(node->then);
            bool then_falls = seq_falls_through(node->then);
            bool* then_state = tc_assigned_snapshot();
            tc_assigned_restore(pre);
            check_node(node->els);
            bool els_falls = node->els ? seq_falls_through(node->els) : true;
            if (then_falls && els_falls) {
                for (int i = 0; i < 1024; i++) {
                    tc_assigned[i] = tc_assigned[i] && then_state[i];
                }
            } else if (!then_falls && els_falls) {
                // else 側の状態（現在の tc_assigned）がそのまま残る
            } else if (then_falls && !els_falls) {
                memcpy(tc_assigned, then_state, sizeof(tc_assigned));
            } else {
                for (int i = 0; i < 1024; i++) {
                    tc_assigned[i] = tc_assigned[i] && then_state[i];
                }
            }
            free(then_state);
            break;
        }
        case ND_WHILE: {
            check_node(node->cond);
            node->cond = boolify(node->cond, node->cond->type);
            // 本体は1回も動かないかもしれないため、本体の中の代入は
            // ループの後では初期化済みにしない（step 170）。条件の
            // 中の代入は少なくとも1回評価されるため残す
            bool* pre = tc_assigned_snapshot();
            tc_loop_depth++;
            check_node(node->then);
            tc_loop_depth--;
            tc_assigned_restore(pre);
            break;
        }
        case ND_FOR: {
            // ループ変数（と分解の葉）は本体の中で初期化済み。
            // 本体の中の代入は、反復が空かもしれないため後へ残さない
            // （step 170）。反復対象の式の代入は1回評価されるため、
            // 単純な代入形だけ後へ残す
            bool* pre = tc_assigned_snapshot();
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
            // 深さの検証（step 137）: ループの外では使えず、深さは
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
            bool* pre = tc_assigned_snapshot();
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
            // 脱糖で選んだ読み取り関数を、従来どおり期待型なしで解決する。
            node->kind = ND_FUNCALL;
            result = check_funcall(node, NULL);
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

// 関数本体を検査する（typecheck の各段で共通の手順）
// 本体の検査終了時点で Drop の候補（配列型の引数と名前付きローカル）
// を fn へ控える。local_types と定義一覧がこの関数のものを指して
// いる間に呼ぶこと。汚染判定と終了時ドロップ一覧の確定は後段解析
// （drop_analysis）が行う
// ---- ブロックスコープのドロップ候補（step 102） ----
// 本体の全ノードを1回ずつ辿り、コールバックを呼ぶ汎用の歩行。
// next の鎖は反復で辿り、再帰は子フィールドだけに使う
typedef void (*ScopeNodeFn)(Node* node, void* ctx);

typedef struct VisSet VisSet;
struct VisSet {
    Node** items;
    int n;
    int cap;
};

static bool vis_seen(VisSet* vs, Node* node) {
    for (int i = 0; i < vs->n; i++) {
        if (vs->items[i] == node) {
            return true;
        }
    }
    return false;
}

static void vis_add(VisSet* vs, Node* node) {
    if (vs->n >= vs->cap) {
        vs->cap = vs->cap ? vs->cap * 2 : 128;
        vs->items = realloc(vs->items, (size_t)vs->cap * sizeof(Node*));
    }
    vs->items[vs->n++] = node;
}

static void walk_scope_rec(Node* node, VisSet* vs, ScopeNodeFn fn, void* ctx) {
    for (Node* cur = node; cur; cur = cur->next) {
        if (vis_seen(vs, cur)) {
            continue;
        }
        vis_add(vs, cur);
        fn(cur, ctx);
        walk_scope_rec(cur->left_child, vs, fn, ctx);
        walk_scope_rec(cur->right_child, vs, fn, ctx);
        walk_scope_rec(cur->cond, vs, fn, ctx);
        walk_scope_rec(cur->then, vs, fn, ctx);
        walk_scope_rec(cur->els, vs, fn, ctx);
        walk_scope_rec(cur->init, vs, fn, ctx);
        walk_scope_rec(cur->args, vs, fn, ctx);
        walk_scope_rec(cur->body, vs, fn, ctx);
    }
}

static void walk_scope_nodes(Node* root, ScopeNodeFn fn, void* ctx) {
    VisSet vs = { NULL, 0, 0 };
    walk_scope_rec(root, &vs, fn, ctx);
    free(vs.items);
}

// step 173: インライン対象タプルを返す呼び出し（通常関数・メソッド・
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

// step 173 fix P1: 検査完了時点の local_types を参照し、型確定前に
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
            if (slot > 0 && slot < 1024 && local_types[slot]
                    && (!c->type || type_has_unknown(c->type))
                    && type_unsafe_for_unknown(local_types[slot])) {
                error_node(n, "インライン化対象タプルを含む型`%s`の変数が型確定前に捕捉されています。変数に型注釈を付けてください",
                    type_text(local_types[slot]));
            }
        }
        validate_unknown_local_reads(n->next);
        return;
    }
    if (n->kind == ND_LVAR) {
        int slot = layout_frame_slot_index(n->offset);
        if (slot > 0 && slot < 1024 && local_types[slot]
                && (!n->type || type_has_unknown(n->type))
                && type_unsafe_for_unknown(local_types[slot])) {
            error_node(n, "インライン化対象タプルを含む型`%s`の変数が型確定前に参照されています。変数に型注釈を付けてください",
                type_text(local_types[slot]));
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

// step 162 / step 173: ローカル・一時スロット・インライン対象タプル引数の
// うちインライン対象タプル型のものへ、成分ワード分の拡張領域を確保する。
// 元の1ワードスロットには拡張領域のアドレスが入る（codegen のプロローグが
// ローカルは 0 初期化、引数は呼び出し側の領域からワード複写する）。
// あわせて、インライン対象タプルを返す呼び出しノードへ一時領域を割り当てる
static void collect_inline_locals(Function* fn) {
    validate_unknown_local_reads(fn->body);
    alloc_inline_call_temps(fn->body);
    fn->inline_locals = NULL;
    for (int slot = 1; slot < 1024; slot++) {
        Type* t = NULL;
        if (slot <= fn->nparams) {
            if (!param_is_inline_tuple(fn, slot - 1)) continue;
            t = fn->param_types[slot - 1];
        } else {
            t = local_types[slot];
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
// （scope_cands）にする。local_types が生きている間に呼ぶこと
static void collect_scope_cand_node(Node* node, void* ctx) {
    Function* fn = ctx;
    if (!node->scope_vars || node->scope_cands) {
        return;
    }
    for (ScopeVar* sv = node->scope_vars; sv; sv = sv->next) {
        int slot = layout_frame_slot_index(sv->offset);
        if (slot < 0 || slot >= 1024) {
            continue;
        }
        // 借用引数（step 106）: 引数スロットは所有でないため候補に
        // しない（通常は引数はスコープ変数にならないが、念のため）
        if (fn && slot >= 1 && slot - 1 < fn->nparams && slot - 1 < 6
                && fn->param_borrow[slot - 1] != BORROW_NONE) {
            continue;
        }
        Type* t = local_types[slot];
        if (!t || (t->kind != TY_ARRAY && t->kind != TY_TUPLE) || tuple_inline_eligible(t)) {
            continue;
        }
        DropVar* dv = calloc(1, sizeof(DropVar));
        dv->offset = sv->offset;
        dv->type = t;
        dv->next = node->scope_cands;
        node->scope_cands = dv;
    }
}

static void snapshot_drop_candidates(Function* fn) {
    fn->drop_cands = NULL;
    // 引数: プロローグの束縛コピーで呼び出しが所有権を持つ。
    // メソッドの self（第0引数）は借用なので除く
    for (int i = 0; i < fn->nparams && i < 6; i++) {
        if (fn->klass && i == 0) {
            continue;
        }
        // 借用引数（step 106）: 呼び出し側の所有物なので解放しない。
        // ドロップ候補から外すことで、終了時ドロップ・付け替え
        // ドロップ・ムーブ元の全てから外れる
        if (fn->param_borrow[i] != BORROW_NONE) {
            continue;
        }
        Type* pt = fn->param_types[i];
        if (!pt || (pt->kind != TY_ARRAY && pt->kind != TY_TUPLE) || tuple_inline_eligible(pt)) {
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
    for (DefName* d = current_local_defs(); d; d = d->next) {
        int slot = layout_frame_slot_index(d->offset);
        if (slot < 0 || slot >= 1024) {
            continue;
        }
        // 借用引数（step 106）: 引数スロットは所有でない
        if (slot >= 1 && slot - 1 < fn->nparams && slot - 1 < 6
                && fn->param_borrow[slot - 1] != BORROW_NONE) {
            continue;
        }
        Type* t = local_types[slot];
        if (!t || (t->kind != TY_ARRAY && t->kind != TY_TUPLE) || tuple_inline_eligible(t)) {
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
    // ブロックで作られた変数のドロップ候補も集める（step 102）
    walk_scope_nodes(fn->body, collect_scope_cand_node, fn);
}

// step 176: prelude の int.__str__ の先頭は共有ゼロ文字列の早期 return。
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

// step 198 / 207: 要素比較がバイト列の等値と一致する prelude の [char] / [int] 版。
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

// step 219: 標準 [int] の == はスカラーの整数比較に解決される。
static void lower_prelude_int_array_count(Function* fn) {
    if (spell_emit_c || !fn->from_prelude || !fn->klass || !fn->klass->origin
            || fn->klass->type->kind != TY_ARRAY || fn->klass->type->elem->kind != TY_INT
            || fn->nparams != 2 || fn->len != 5 || memcmp(fn->name, "count", 5)
            || !fn->body) {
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
    call->name = "__rt_spell_int_array_count";
    call->len = (int)strlen(call->name);
    call->tok = tok;
    call->builtin = BUILTIN_INT_ARRAY_COUNT;
    call->args = self;
    Node* ret = create_node(ND_RETURN);
    ret->tok = tok;
    ret->left_child = call;
    fn->body = ret;
}

// step 222: 先頭要素の添え字検査と診断位置を保ち、残りを直接走査する。
static void lower_prelude_int_array_max(Function* fn) {
    if (spell_emit_c || !fn->from_prelude || !fn->klass || !fn->klass->origin
            || fn->klass->type->kind != TY_ARRAY || fn->klass->type->elem->kind != TY_INT
            || fn->nparams != 1 || fn->len != 3 || memcmp(fn->name, "max", 3)
            || !fn->body || fn->body->kind != ND_ASSIGN
            || fn->body->right_child->kind != ND_INDEX) {
        return;
    }

    Node* first = fn->body->right_child;
    Token* tok = first->tok;
    Node* self = create_node(ND_LVAR);
    *self = *first->left_child;
    self->next = first;

    Node* call = create_node(ND_FUNCALL);
    call->name = "__rt_spell_int_array_max";
    call->len = (int)strlen(call->name);
    call->tok = tok;
    call->builtin = BUILTIN_INT_ARRAY_MAX;
    call->args = self;
    Node* ret = create_node(ND_RETURN);
    ret->tok = tok;
    ret->left_child = call;
    fn->body = ret;
}

// step 202 / 213: prelude の str.find / str.__lt__ に文字配列を渡す。
static void lower_prelude_str_pair(Function* fn) {
    if (spell_emit_c || !fn->from_prelude || !fn->klass
            || fn->klass != find_class("str", 3) || fn->nparams != 2 || !fn->body) {
        return;
    }

    bool is_find = fn->len == 4 && !memcmp(fn->name, "find", 4);
    bool is_lt = fn->len == 6 && !memcmp(fn->name, "__lt__", 6);
    if (!is_find && !is_lt) {
        return;
    }

    Token* tok = fn->body->tok;
    Node* call = create_node(ND_FUNCALL);
    call->name = is_find ? "__rt_spell_str_find" : "__rt_spell_str_lt";
    call->len = (int)strlen(call->name);
    call->tok = tok;
    call->builtin = is_find ? BUILTIN_STR_FIND : BUILTIN_STR_LT;
    Node** arg = &call->args;
    for (int i = 0; i < 2; i++) {
        Node* str = create_node(ND_LVAR);
        str->name = i == 0 ? "self" : (is_find ? "t" : "o");
        str->len = i == 0 ? 4 : 1;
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

// step 214: 呼び出し解決はそのままに、標準の出力ループだけを置き換える。
static void lower_prelude_print_str(Function* fn) {
    if (spell_emit_c || !fn->from_prelude || fn->klass || fn->nparams != 1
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

// step 218: 標準の str(out) が呼ばれる場合だけ結果を直接構築する。
static void lower_prelude_str_upper(Function* fn) {
    if (spell_emit_c || !fn->from_prelude || !fn->klass
            || fn->klass != find_class("str", 3) || fn->nparams != 1
            || fn->len != 5 || memcmp(fn->name, "upper", 5) || !fn->body
            || find_callable(NULL, "str", 3)) {
        return;
    }

    Token* tok = fn->body->tok;
    Node* self = create_node(ND_LVAR);
    self->name = "self";
    self->len = 4;
    self->offset = layout_param_offset(0);
    self->tok = tok;
    Node* call = create_node(ND_FUNCALL);
    call->name = "__rt_spell_str_upper";
    call->len = (int)strlen(call->name);
    call->builtin = BUILTIN_STR_UPPER;
    call->tok = tok;
    call->args = str_chars_member(self, tok);
    Node* ret = create_node(ND_RETURN);
    ret->tok = tok;
    ret->left_child = call;
    fn->body = ret;
}

static void check_function_body(Function* fn) {
    lower_prelude_str_upper(fn);
    lower_prelude_print_str(fn);
    lower_prelude_array_eq(fn);
    lower_prelude_int_array_count(fn);
    lower_prelude_int_array_max(fn);
    lower_prelude_str_pair(fn);
    fn->tc_in_progress = true;
    lower_prelude_int_str(fn);
    // 戻り経路は検査前の元の AST で判定する（step 170）
    bool body_falls = seq_falls_through(fn->body);
    Node* tail_expr = tail_expr_candidate(fn->body);
    memset(local_types, 0, sizeof(local_types));
    memset(tc_assigned, 0, sizeof(tc_assigned));
    tc_enclosing_depth = 0;
    ensure_defs(fn);
    current_fn = fn;
    current_return = fn->return_type;
    current_bare_return = false;
    current_valued_return = false;
    // 借用引数の実体化用の一時スロット（step 106）
    fn->tc_temp_next = layout_next_frame_offset(fn->stack_size);
    // 借用は配列型の引数だけ（step 106）。構文上の注釈は parse で
    // 止めているが、ジェネリクス実体化で型引数がクラスに化ける
    // 場合があるため、ここでも実体化後の型で止める
    for (int i = 0; i < fn->nparams && i < 6; i++) {
        if (fn->param_borrow[i] != BORROW_NONE && fn->param_types[i]
                && fn->param_types[i]->kind == TY_CLASS && fn->name_tok) {
            error_at_token(fn->name_tok, "借用引数は配列型の引数にだけ付けられますが、関数`%.*s`の引数%dはクラス型です", fn->len, fn->name, i + 1);
        }
    }
    for (int i = 0; i < fn->nparams && i < 6; i++) {
        tc_assigned[i + 1] = true;
        if (fn->param_types[i]) {
            local_types[i + 1] = fn->param_types[i];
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
        // step 171: `=> 式` とプレースホルダラムダの式本体。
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
            // 暗黙リターンは廃止（step 140）: 末尾の式文はただの文として
            // 評価され、戻り値にはならない
            check_node(*link);
        }
    }
    collect_inline_locals(fn);
    if (fn->tc_temp_next > layout_next_frame_offset(fn->stack_size)) {
        int max_off = fn->tc_temp_next - layout_word_bytes();
        fn->stack_size = layout_align_frame_bytes(max_off);
    }
    // 戻り経路検査（step 170）: 非 void の関数は全経路で返すこと。
    // main / __init__ / 入口関数は check_return_path 側で除外する
    check_return_path(fn, body_falls, tail_expr, current_valued_return,
        fn->body ? fn->body->tok : NULL);
    // 明示 return で戻り型が決まらなかった関数は void として確定
    // させる（step 140）。main（末尾落ちは 0 を返す決まり）と
    // __init__（戻り値は構築されるインスタンス）は対象外。
    // 型不明の値あり return がある関数（引数をそのまま返す等）は
    // 従来どおり未確定のままにする
    if (!fn->return_type && !current_valued_return && !is_main_fn && !is_init_fn) {
        fn->return_type = &ty_void;
    }
    snapshot_drop_candidates(fn);
    fn->tc_in_progress = false;
    fn->tc_done = true;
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
    if (n->func && n->func->klass && n->func->klass->origin) {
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

// ---- Drop の後段解析（step 101） ----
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

typedef struct IntSet IntSet;
struct IntSet {
    int v;
    IntSet* next;
};
static bool iset_has(IntSet* s, int v) {
    for (; s; s = s->next) {
        if (s->v == v) {
            return true;
        }
    }
    return false;
}
static void iset_add(IntSet** s, int v) {
    if (iset_has(*s, v)) {
        return;
    }
    IntSet* n = calloc(1, sizeof(IntSet));
    n->v = v;
    n->next = *s;
    *s = n;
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
    FnTaint* next;
};
static FnTaint* fn_taints;
static NameSet* tainted_globals;

static IntSet** taint_slots_of(Function* fn) {
    for (FnTaint* t = fn_taints; t; t = t->next) {
        if (t->fn == fn) {
            return &t->slots;
        }
    }
    FnTaint* t = calloc(1, sizeof(FnTaint));
    t->fn = fn;
    t->next = fn_taints;
    fn_taints = t;
    return &t->slots;
}

static bool fn_body_checked(Function* fn) {
    return fn->is_lambda ? fn->lambda_checked : fn->tc_done;
}

// 式が「アドレス値」なら、その発生源（OP_ADDR ノード）を返す。
// アドレス ± int の形は透過する。それ以外は NULL
static Node* addr_source(Node* e) {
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
static bool addr_owner(Node* addr, int* off, char** gname, int* glen) {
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

// step 173 fix P2: temp_offset == 0 フォールバック由来の boundary_box を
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
    if (e->builtin) {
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
            // 内包表記の書き換えブロック（step 134）
            return e->comp_block;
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

// 引数の型が「被呼び出し側で束縛コピーがかかる」と保証するか。
// 配列型で中まで型が確定している場合だけ、プロローグのコピーが
// 値全体を独立させる。型不明を含む場合は内側が共有されうる
static bool param_copies(Type* pt) {
    return pt && (pt->kind == TY_ARRAY || pt->kind == TY_TUPLE) && !type_has_unknown(pt);
}

// 呼び出しの引数 idx（メソッド・構築は self を除いた数え方）に
// 対応する引数の型。分からなければ NULL
static Type* call_param_type(Node* call, int idx) {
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
    if (pi < 0 || pi >= 6) {
        return NULL;
    }
    return fn->param_types[pi];
}

// 呼び出しの引数 idx へ渡したアドレスが、被呼び出し側で逃げるか。
// idx = -1 はメソッドのレシーバ（第0引数）。組み込みプリミティブは
// 値を保持しないため逃げない。関数値経由・extern・未解決は、
// 逃げる側に倒す
static bool call_addr_escapes(Node* call, int idx) {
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
    if (pi < 0 || pi >= 6) {
        return true;
    }
    return fn->param_escape[pi];
}

// ---- エスケープ要約 ----
//
// 関数の引数の値が、関数の外へ逃げる（保存・返却・捕捉・逃がす
// 関数への受け渡し）かどうかを、引数ごとに求める。アドレス引数の
// 判定に使うが、値そのものの流れを追うため型は見ない（int の仮引数
// 経由で住所が洗浄されることはない: 受け渡しの連鎖のどこかで
// 型不明の引数に渡れば、そこでデリファレンス可能な住所として
// 扱われうるため、連鎖は全部たどる）

// 式が、追跡中のスロットの値そのもの（± int の演算と ND_COPY 越し
// を含む）か
static bool is_tracked_value(Node* e, IntSet* slots) {
    if (!e) {
        return false;
    }
    if (e->kind == ND_LVAR) {
        return iset_has(slots, e->offset);
    }
    if (e->kind == ND_COPY
            || (e->kind == ND_RANGESUM && e->val == 3)) {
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
            summary_scan_expr(e->left_child, sc, true);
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
                // 束縛コピーされる引数（step 96）は、呼び先が見るのが
                // 複製だけなので、保存・返却されても元の値は逃げない
                // （step 102 で精密化。レシーバは借用なので対象外）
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
            // リテラルの要素はヒープの配列へ格納される
            for (Node* el = e->body; el; el = el->next) {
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
            // 番兵化の包み（step 164）は値をそのまま届ける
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

// fn の第 pi 引数についてエスケープ要約を求める
static void compute_param_escape(Function* fn, int pi) {
    SummaryScan sc;
    sc.aliases = NULL;
    sc.escaped = false;
    sc.grew = false;
    iset_add(&sc.aliases, layout_param_offset(pi));
    do {
        sc.grew = false;
        sc.escaped = false;
        summary_scan_list(fn->body, &sc);
    } while (sc.grew && !sc.escaped);
    fn->param_escape[pi] = sc.escaped;
    while (sc.aliases) {
        IntSet* s = sc.aliases;
        sc.aliases = s->next;
        free(s);
    }
}

static void compute_ret_owned(Function* prog);

static void compute_summaries(Function* prog) {
    bool changed = true;
    while (changed) {
        changed = false;
        for (Function* fn = prog; fn; fn = fn->next) {
            if (!fn_body_checked(fn)) {
                continue;
            }
            for (int pi = 0; pi < fn->nparams && pi < 6; pi++) {
                if (fn->param_escape[pi]) {
                    continue;
                }
                compute_param_escape(fn, pi);
                if (fn->param_escape[pi]) {
                    changed = true;
                }
            }
        }
    }
    // step 125: param_escape の確定後に returns_owned を求める
    compute_ret_owned(prog);
}

// ---- step 125: クラスインスタンスの「生成」判定と returns_owned 要約 ----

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
        return !e->func->param_escape[0];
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
static bool gen_is_generation_expr(Node* e) {
    if (e && e->kind == ND_RANGESUM && e->val == 3) {
        return gen_is_generation_expr(e->left_child);
    }
    if (!e || !e->type || e->type->kind != TY_CLASS) {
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
            // fill は全スロットで共有される格納（step 125 時点の
            // 意味論）。候補が fill に現れたらエスケープとして扱う。
            // 個数側は通常の読み
            owned_scan_expr(e->left_child, sc, true);
            owned_scan_expr(e->right_child, sc, false);
            return;
        case ND_ARRAY: {
            for (Node* a = e->body; a; a = a->next) {
                owned_scan_expr(a, sc, true);
            }
            return;
        }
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

// step 239: 入場時コピーを省くには、引数自身の変更・流出と、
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

static unsigned implicit_ro_params(const Function* fn) {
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
// 引数は呼び出し元に所有を残す。通常の直接呼び出しには要約を使う。
static bool call_may_implicitly_borrow(Function* prog, const Node* call, int index) {
    unsigned bit = 1u << index;
    if (call->kind != ND_VCALL) {
        return call->kind == ND_FUNCALL && !call->klass && call->func
            && (call->func->implicit_ro_params & bit);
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

typedef struct RetList RetList;
struct RetList {
    Node* ret;
    RetList* next;
};

static void owned_collect_returns(Node* e, RetList** out) {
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
        if (gen_is_generation_expr(c)) {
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
        iset_add(taint_slots_of(ts->fn), off);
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
                // 借用引数への合成アドレス（step 106）: 被呼び出し側の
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
                        int glen;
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
                        iset_add(taint_slots_of(ts->fn), t->offset);
                    } else if (t->kind == ND_GVAR && t->name) {
                        nset_add(&tainted_globals, t->name, t->len);
                    }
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
            // 本体は別の関数。捕捉は値コピーなので汚染事由にならない
            return;
        case ND_RANGESUM:
            // 番兵化の包み（step 164）は値をそのまま届ける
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
    IntSet* taints;         // この関数の汚染スロット（step 126a）
    struct {
        int off;
        bool global;
        char* name;
        int len;
    } pins[32];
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
    return gt && (gt->kind == TY_ARRAY || gt->kind == TY_TUPLE)
        && !global_tuple_inline(&probe);
}

static bool root_is_pinned(AnnotScan* as, bool global, int off, char* name, int len) {
    for (int i = 0; i < as->npins; i++) {
        if (as->pins[i].global != global) {
            continue;
        }
        if (global) {
            if (as->pins[i].len == len && !memcmp(as->pins[i].name, name, len)) {
                return true;
            }
        } else if (as->pins[i].off == off) {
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

// 場所（代入・append の対象）を根まで辿る。ND_INDEX とフィールド
// アクセス（メソッド参照でない ND_MEMBER）だけを降りる。経路に
// メンバを含むかどうかを has_member に返す（step 126a）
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

// メンバを含む場所の根として認めるローカルか（step 126a）。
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

// 配列クラス（array<T> / __array_ext<T, U> の実体）の書き換え可能な
// メソッドの self を根とする要素の場所か（step 172 fix P2-1）。self は
// 呼び出し側の配列を借りるため終了時ドロップ候補には入らないが、
// 配列の各要素はその配列が一意に所有する（要素の読み取りは常に
// 複製を返す）。step 126a のメンバ経路（`self.vs[i] = v`）と同じ根拠で、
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

// メンバを含む場所の根として認めるグローバルか（step 126a）。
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
static void annot_multiassign(Node* block, AnnotScan* as) {
    // ループ分解（step 160）の葉は借用で、束縛コピーが無いため
    // ムーブ化の対象は無く、同名葉の重複束縛で先行する借用成分を
    // 解放してはいけない。退避スロットは隠し要素変数・添字
    // カウンタの読みを持つだけで生成値の所有も無い
    if (block->loop_unpack) {
        return;
    }
    int n = block->array_len;
    if (n <= 0) {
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
        if (!rhs || rhs->kind != ND_COPY) {
            continue;
        }
        Node* core = rhs->left_child;
        if (!core || core->kind != ND_LVAR) {
            continue;
        }
        // 対応する退避は、束縛の並び順ではなく右辺スロットの
        // オフセットで引く（捨て葉 `_` の束縛が無いと、並び順では
        // 対応がずれるため。step 156 の Luna レビュー裁定の修正）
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
        if (rhs_is_owned_fresh(v)) {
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
    for (int k = 0; k < nbind; k++) {
        Node* b = binds[k];
        Node* t = b->left_child;
        if (!t || (t->kind != ND_LVAR && t->kind != ND_GVAR)
                || !t->type || (t->type->kind != TY_ARRAY && t->type->kind != TY_TUPLE)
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
            // 生成した箱は複写時点で解放済み（step 162）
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
        if (tv->type && tv->type->kind == TY_CLASS) {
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

static void annot_scan(Node* n, AnnotScan* as) {
    if (!n) {
        return;
    }
    if (n->kind == ND_WHILE && (n->pin_off != 0 || n->pin_global)) {
        // 借用ループ: 本体の中では根へのドロップを付けない
        annot_scan(n->cond, as);
        if (as->npins < 32) {
            as->pins[as->npins].off = n->pin_off;
            as->pins[as->npins].global = n->pin_global;
            as->pins[as->npins].name = n->pin_name;
            as->pins[as->npins].len = n->pin_len;
            as->npins++;
            annot_scan(n->then, as);
            as->npins--;
        } else {
            // ピンが満杯でこの反復対象を記録できない。本体の中では
            // どの根が反復対象か分からないため、部分木全体の
            // ドロップを禁止する（unpinned が効いている間は
            // root_drop_blocked が常に真になる）
            as->unpinned++;
            annot_scan(n->then, as);
            as->unpinned--;
        }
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
    if (n->kind == ND_ASSIGN && n->bind_real && !n->multi_bind) {
        Node* t = n->left_child;
        if (t->kind == ND_LVAR && t->name) {
            // 付け替えドロップ: 終了時ドロップ対象の変数は、付け替え
            // 時点の値もそのスロットの所有である。ただし、その変数を
            // 反復中の借用ループの本体では解放しない（反復は開始時点
            // のブロックを読み続ける）
            if (root_drop_blocked(as, false, t->offset, NULL, 0)) {
                n->drop_veto = true;
                n->drop_old = false;
            } else if (!n->drop_veto && iset_has(as->drop_slots, t->offset)) {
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
            // 要素への格納）は step 126a で対象に加えた: 根の値
            // そのものの所有ではなく、根の無汚染をもって場所の
            // 所有を根拠にする。生成コードの評価順は右辺が先で、
            // 対象のアドレスは右辺の評価後に計算し、解放は格納の
            // 直前に現在のスロット値に対して行う（gen_assign。
            // step 126 で Python 順に揃えた）。そのため右辺が呼び
            // 出し等で基底やスロット自体を書き換えていても、解放
            // 対象は常に「その場所が今所有する値」であり、右辺の
            // 値は束縛コピー済みで独立している。step 158 までは
            // 「アドレスを右辺より先に計算する」という古い前提で
            // 副作用のある右辺では付けていなかったが、その前提は
            // step 126 以降成り立っておらず、フィールド配列の
            // 要素へ呼び出し結果を格納する形（LazySegTree の
            // apply_node 等）が反復ごとに旧値を漏らしていた
            Type* elem = t->type;
            if (elem && (elem->kind == TY_ARRAY || elem->kind == TY_TUPLE)
                    && !(t->kind == ND_INDEX && tuple_inline_eligible(elem))
                    && !field_tuple_inline(member_field(t))) {
                bool has_member;
                Node* root = place_chain_root(t, &has_member);
                if (root->kind == ND_LVAR && root->name
                        && root_drop_blocked(as, false, root->offset, NULL, 0)) {
                    n->drop_veto = true;
                    n->drop_old = false;
                } else if (root->kind == ND_GVAR && root->name
                        && root_drop_blocked(as, true, 0, root->name, root->len)) {
                    n->drop_veto = true;
                    n->drop_old = false;
                } else if (!n->drop_veto && root->kind == ND_LVAR && root->name
                        && (has_member
                            ? place_root_local_ok(as, root->offset)
                            : (iset_has(as->drop_slots, root->offset)
                                || array_method_self_root_ok(as, root)))) {
                    n->drop_old = true;
                    n->drop_depth = array_depth(elem);
                } else if (!n->drop_veto && root->kind == ND_GVAR && root->name
                        && (has_member
                            ? place_root_global_ok(root->name, root->len)
                            : global_droppable(root->name, root->len))) {
                    n->drop_old = true;
                    n->drop_depth = array_depth(elem);
                }
            }
        }
    }
    if (n->kind == ND_APPEND && n->append_checked) {
        // 成長時の古いブロック解放: 根の変数が所有し、借用ループの
        // 本体でない場合だけ（浅い解放: 要素は新しいブロックへ移る）。
        // 経路にメンバを含む対象（`self._a.append` のようなフィールド
        // の配列への append）は step 126a で対象に加えた: バッキング
        // はフィールドが一意に所有し、生成コードは引数の評価後に
        // スロットから現在のポインタを読み直す規約のため、右辺の
        // 干渉は問わない。根の判定は代入と同じく無汚染をもって行う
        bool has_member;
        Node* root = place_chain_root(n->left_child, &has_member);
        if (root && root->kind == ND_LVAR && root->name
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

// ---- 文の一時値のドロップ（step 102 第3部） ----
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

// 一時値として所有できる値を作る式か（step 96 の所有の前提と
// 同じ集合: リテラル・複製・内包表記・配列を返す呼び出し）
static bool temp_is_producer(Node* e) {
    if (!e || !e->type) {
        return false;
    }
    // step 125: クラスインスタンスの生成も文の一時値として持ち上げ、
    // 文スコープのドロップで解放する（無条件。エスケープ位置では
    // hoist 側の escape 追跡が持ち上げ自体を止める）
    if (e->type->kind == TY_CLASS) {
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
            // 内包表記の書き換えブロック（step 134）
            return e->comp_block;
        case ND_FUNCALL:
        case ND_MCALL:
        case ND_VCALL:
            return rhs_is_owned_fresh(e);
        default:
            return false;
    }
}

// 評価順を変えてはいけない副作用のあるノードか
static bool temp_is_effect(Node* e) {
    // 内包表記の書き換えブロックは中へ入って走査できないが、反復
    // プロトコルの呼び出しと要素式の評価を必ず伴うため、副作用の
    // ある側に倒す（step 134。後ろの生成子がこのブロックを越えて
    // 退避されるのを防ぐ）
    if (e->kind == ND_BLOCK && e->comp_block) {
        return true;
    }
    // 共有文字列リテラル（step 104）は静的な共有インスタンスへの
    // 参照を返すだけで、実行時の評価を持たない（生成コードは
    // アドレスの lea のみ）。呼び出しの形をしていても副作用は無い
    if (e->kind == ND_FUNCALL && e->lit_id > 0) {
        return false;
    }
    switch (e->kind) {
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
    if (idx >= 0 && param_copies(call_param_type(call, idx))) {
        return false;
    }
    return call_addr_escapes(call, idx);
}

// 射影（添え字・フィールド読み）の結果が、基底のバッキングを
// 生かし続ける必要があるか（step 126a）。スカラーは値そのものが
// 複製され、クラス参照と関数値はブロックの外の実体への参照
// （解放は step 125 の生成管理や実体側の所有が担う）なので、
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

// 式の中の一時値を退避する。escape はこの式の値が所有の移る
// 位置にあること、always はこの式が必ず評価されることを示す。
// 退避した場合は一時スロットの読み取りノードを返す
static Node* hoist_expr(Node* e, TempHoist* th, bool escape, bool always) {
    if (!e) {
        return NULL;
    }
    // アセンブリでは共有リテラルを静的参照として出力する。
    // 構築用の文字配列を走査すると、使わない確保と解放が残る。
    // C バックエンドでは構築引数を実際に評価する。
    if (!spell_emit_c && e->kind == ND_FUNCALL && e->lit_id > 0) {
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
            // 複製元・箱詰め元の値は元の側が所有し続ける（ND_COPY と同じ）
            e->left_child = hoist_expr(e->left_child, th, false, always);
            break;
        case ND_TINDEX:
            // タプルの要素読み（step 157）: 射影として ND_INDEX と
            // 同じ扱い（添え字は定数で子を持たない）
            e->left_child = hoist_expr(e->left_child, th,
                proj_result_keeps_base(e->type) ? escape : false, always);
            break;
        case ND_NEWARRAY:
            // fill は各スロットへ格納される。配列の fill はスロット
            // ごとに複製されるため元の値は文末で死ぬが、クラス型の
            // fill は全スロットで共有される（step 125 時点の意味論）
            // ため、格納として扱い退避しない
            e->left_child = hoist_expr(e->left_child, th,
                e->left_child->type
                    && e->left_child->type->kind == TY_CLASS,
                always);
            e->right_child = hoist_expr(e->right_child, th, false, always);
            break;
        case ND_COPY:
            // 複製元の値は複製元が所有し続ける
            e->left_child = hoist_expr(e->left_child, th, false, always);
            break;
        case ND_INDEX:
        case ND_SAFEIDX:
            // 射影の結果が何を生むかで切り分ける（step 126a）:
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
        case ND_MEMBER:
            e->left_child = hoist_expr(e->left_child, th,
                proj_result_keeps_base(e->type) ? escape : false, always);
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
            bool carries_value = e->type->kind == TY_ARRAY || e->type->kind == TY_TUPLE;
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
            if (e->kind == ND_MCALL) {
                // 充填生成は要素式を直接評価する。リテラルの中は走査し、
                // 配列自身の確保・解放を一時変数へ持ち上げない。
                e->left_child = hoist_expr(e->left_child, th,
                    e->array_repeat_fill || temp_call_escapes(e, -1), always);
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
            // 内包表記の書き換えブロックは中に入らないが、それ
            // 自体は一時値として扱える（step 134）。通常のブロック
            // は従来どおり文の形として hoist_stmt に任せる
            if (e->comp_block) {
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
    bool stash = th->stash_in_place || e->kind == ND_CONDITIONAL;
    if (temp_is_producer(e) && !escape && (stash || (always && !effect_before))) {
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

static Node* hoist_stmt(Node* s, TempHoist* th);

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
                return s;
            }
            // 条件の中の一時値は、反復ごとに作り直して捨てる形へ
            // 書き換える: 条件の退避と評価をループ本体の先頭へ
            // 移し、本来の条件が偽なら break する
            Node* binds = th->binds;
            DropVar* drops = th->drops;
            hoist_reset_stmt(th);
            Node* orig_then = hoist_stmt(s->then, th);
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

// ブロック終了ドロップの確定（step 102）: scope_cands のうち、
// この関数のドロップ対象スロット（drop_slots）に残ったものだけを
// scope_drops へ移す
static void fill_scope_drop_node(Node* node, void* ctx) {
    AnnotScan* as = ctx;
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

// ---- last-use ムーブ（step 102 第4部） ----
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
    struct {
        int off;
        bool global;
        char* name;
        int len;
    } pins[32];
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
    walk_scope_nodes(n, lu_contains_cb, &sc);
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
    walk_scope_nodes(n, lu_occ_cb, &sc);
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
        || lu_scan_except(n->args, lu)
        || lu_scan_except(n->body, lu)
        || lu_scan_except(n->next, lu);
}

// 源が現在のピンの対象か
static bool lu_src_pinned(LastUse* lu) {
    for (int i = 0; i < lu->npins; i++) {
        if (lu->src_global) {
            if (lu->pins[i].global && lu->pins[i].len == lu->src_len
                    && !memcmp(lu->pins[i].name, lu->src_name, (size_t)lu->src_len)) {
                return true;
            }
        } else if (!lu->pins[i].global && lu->pins[i].off == lu->src_off) {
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
    if (n->kind == ND_WHILE && (n->pin_off != 0 || n->pin_global)) {
        if (lu_pin_walk(n->cond, lu)) {
            return true;
        }
        bool found;
        if (lu->npins < 32) {
            lu->pins[lu->npins].off = n->pin_off;
            lu->pins[lu->npins].global = n->pin_global;
            lu->pins[lu->npins].name = n->pin_name;
            lu->pins[lu->npins].len = n->pin_len;
            lu->npins++;
            found = lu_pin_walk(n->then, lu);
            lu->npins--;
        } else {
            lu->unpinned++;
            found = lu_pin_walk(n->then, lu);
            lu->unpinned--;
        }
        if (found) {
            return true;
        }
        return lu_pin_walk(n->next, lu);
    }
    return lu_pin_walk(n->left_child, lu)
        || lu_pin_walk(n->right_child, lu)
        || lu_pin_walk(n->cond, lu)
        || lu_pin_walk(n->then, lu)
        || lu_pin_walk(n->els, lu)
        || lu_pin_walk(n->init, lu)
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
                || lu_contains(n->then, lu->site)) {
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
    // ゼロ化した源を2周目に読み直してしまう（step 102 の
    // back-edge 考慮の漏れ。束縛・引数・append の全サイト種別で
    // segfault した）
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
    // 引数サイト: 束縛コピーされる引数への変数の読み取り
    if (n->kind == ND_FUNCALL || n->kind == ND_MCALL || n->kind == ND_VCALL) {
        int i = 0;
        for (Node* a = n->args; a; a = a->next, i++) {
            if ((a->kind == ND_LVAR || a->kind == ND_GVAR)
                    && a->type && a->type->kind == TY_ARRAY
                    && param_copies(call_param_type(n, i))
                    && !call_may_implicitly_borrow(prog, n, i)) {
                LastUse lu = { 0 };
                lu.site = a;
                lu.site_is_assign = false;
                lu.src_global = a->kind == ND_GVAR;
                lu.src_off = a->kind == ND_LVAR ? a->offset : 0;
                lu.src_name = a->name;
                lu.src_len = a->len;
                if (lu_eligible(prog, fn, &lu, as)) {
                    a->move_read = true;
                    a->transfer_kind = TRANSFER_OWNERSHIP;
                }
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
    lastuse_scan(prog, fn, n->args, as);
    lastuse_scan(prog, fn, n->body, as);
    lastuse_scan(prog, fn, n->next, as);
}

// ---- ループ変数の値域証明（step 115） ----
//
// 範囲ループ（step 109/110 で特殊化された形）の本体にある添え字
// について、ループ変数の値域と配列の長さの事実から、
//   - 添え字が常に許可範囲（-len..len-1）に収まる → idx_trusted
//     を付けて実行時確認を省く
//   - 添え字がどの反復でも範囲外 → 位置つきコンパイルエラー
//   - それ以外 → 従来どおり実行時確認を残す
// の3分岐を行う後段解析。長さの事実は、関数本体を文順に辿る
// 流れ解析で伝播させる（代入で作り、append で伸ばし、呼び出しや
// 借用で壊れるものは落とす）。証明に少しでも疑いがあれば確認を
// 残す側に倒す。誤って trusted にすると範囲外アクセスが静かに
// メモリを壊すため、無効化条件は保守的に取る

// 変数の同一性（ローカルはスロット、グローバルは名前）
typedef struct {
    bool global;
    int off;
    char* name;
    int nlen;
} RpKey;

static RpKey rp_key_of_node(Node* var) {
    RpKey k;
    k.global = var->kind == ND_GVAR;
    k.off = var->offset;
    k.name = var->name;
    k.nlen = var->len;
    return k;
}

static bool rp_key_eq(const RpKey* a, const RpKey* b) {
    if (a->global != b->global) {
        return false;
    }
    if (a->global) {
        return a->nlen == b->nlen && !memcmp(a->name, b->name, a->nlen);
    }
    return a->off == b->off;
}

static AffAtom rp_var_atom(const RpKey* k) {
    AffAtom at;
    at.kind = AFF_VAR;
    at.global = k->global;
    at.off = k->off;
    at.name = k->name;
    at.nlen = k->nlen;
    return at;
}

static AffAtom rp_len_atom(const RpKey* k) {
    AffAtom at = rp_var_atom(k);
    at.kind = AFF_LEN;
    return at;
}

static bool rp_form_mentions_key(const AffForm* f, const RpKey* k) {
    AffAtom va = rp_var_atom(k);
    AffAtom la = rp_len_atom(k);
    return aff_mentions(f, &va) || aff_mentions(f, &la);
}

// ---- 長さ・値の事実の集合 ----
typedef struct {
    RpKey key;
    int kind;   // 0 = VAL（int 変数の値）、1 = LEN（配列変数の長さ）
    AffForm form;
} RpFact;

typedef struct {
    RpFact* v;
    int n;
    int cap;
} RpFacts;

static void rp_facts_init(RpFacts* fs) {
    fs->v = NULL;
    fs->n = 0;
    fs->cap = 0;
}

static void rp_facts_dispose(RpFacts* fs) {
    free(fs->v);
    fs->v = NULL;
    fs->n = 0;
    fs->cap = 0;
}

static void rp_facts_copy(RpFacts* dst, const RpFacts* src) {
    rp_facts_init(dst);
    if (src->n > 0) {
        dst->v = malloc(sizeof(RpFact) * src->n);
        memcpy(dst->v, src->v, sizeof(RpFact) * src->n);
        dst->n = src->n;
        dst->cap = src->n;
    }
}

static int rp_facts_find(const RpFacts* fs, const RpKey* key, int kind) {
    for (int i = 0; i < fs->n; i++) {
        if (fs->v[i].kind == kind && rp_key_eq(&fs->v[i].key, key)) {
            return i;
        }
    }
    return -1;
}

static void rp_facts_remove_at(RpFacts* fs, int idx) {
    memmove(&fs->v[idx], &fs->v[idx + 1], sizeof(RpFact) * (fs->n - idx - 1));
    fs->n--;
}

// 事実を登録する。自変数の原子を言及する形式は、自己参照の
// 等式になってしまうため登録しない（落とす）
static void rp_facts_set(RpFacts* fs, const RpKey* key, int kind, const AffForm* form) {
    int idx = rp_facts_find(fs, key, kind);
    if (idx >= 0) {
        rp_facts_remove_at(fs, idx);
    }
    if (rp_form_mentions_key(form, key)) {
        return;
    }
    if (fs->n >= fs->cap) {
        fs->cap = fs->cap ? fs->cap * 2 : 16;
        fs->v = realloc(fs->v, sizeof(RpFact) * fs->cap);
    }
    fs->v[fs->n].key = *key;
    fs->v[fs->n].kind = kind;
    fs->v[fs->n].form = *form;
    fs->n++;
}

// 変数への書き込みで壊れる事実を落とす（その変数の VAL / LEN と、
// その変数の原子を言及する全ての事実）
static void rp_facts_drop_key(RpFacts* fs, const RpKey* key) {
    for (int i = fs->n - 1; i >= 0; i--) {
        if (rp_key_eq(&fs->v[i].key, key)
                || rp_form_mentions_key(&fs->v[i].form, key)) {
            rp_facts_remove_at(fs, i);
        }
    }
}

// 長さだけが変わる場合（append）に、LEN と LEN 原子への言及を落とす
static void rp_facts_drop_len(RpFacts* fs, const RpKey* key) {
    AffAtom la = rp_len_atom(key);
    for (int i = fs->n - 1; i >= 0; i--) {
        if ((fs->v[i].kind == 1 && rp_key_eq(&fs->v[i].key, key))
                || aff_mentions(&fs->v[i].form, &la)) {
            rp_facts_remove_at(fs, i);
        }
    }
}

// 利用者定義関数の呼び出しで壊れる事実を落とす（グローバルの
// VAL / LEN と、グローバルの原子を言及する全ての事実）
static void rp_facts_drop_globals(RpFacts* fs) {
    for (int i = fs->n - 1; i >= 0; i--) {
        bool drop = fs->v[i].key.global;
        for (int j = 0; !drop && j < fs->v[i].form.n; j++) {
            drop = fs->v[i].form.atoms[j].global;
        }
        if (drop) {
            rp_facts_remove_at(fs, i);
        }
    }
}

// 分岐の合流: 両方に同じ形で残っている事実だけを残す
static void rp_facts_meet(RpFacts* out, const RpFacts* a, const RpFacts* b) {
    rp_facts_init(out);
    for (int i = 0; i < a->n; i++) {
        int j = rp_facts_find(b, &a->v[i].key, a->v[i].kind);
        if (j >= 0 && aff_eq(&a->v[i].form, &b->v[j].form)) {
            if (out->n >= out->cap) {
                out->cap = out->cap ? out->cap * 2 : 16;
                out->v = realloc(out->v, sizeof(RpFact) * out->cap);
            }
            out->v[out->n++] = a->v[i];
        }
    }
}

static bool rp_facts_eq(const RpFacts* a, const RpFacts* b) {
    if (a->n != b->n) {
        return false;
    }
    for (int i = 0; i < a->n; i++) {
        int j = rp_facts_find(b, &a->v[i].key, a->v[i].kind);
        if (j < 0 || !aff_eq(&a->v[i].form, &b->v[j].form)) {
            return false;
        }
    }
    return true;
}

// ---- 証明器: 形式が 0 以上だと示す ----
// 前提は「LEN 原子は 0 以上」と、仮定として渡された形式（全て
// 0 以上）の列だけ。示せなければ false（証明を諦める）
static bool aff_lower_bound(const AffForm* f, long* out) {
    long lb = f->c;
    for (int i = 0; i < f->n; i++) {
        if (f->coeff[i] > 0) {
            if (f->atoms[i].kind != AFF_LEN) {
                return false;
            }
            // LEN 原子は 0 以上なので、項は 0 以上
        } else if (f->coeff[i] < 0) {
            // 原子の上限が無いため、下限を確定できない
            return false;
        }
    }
    *out = lb;
    return true;
}

// out = ka * a + kb * b
static bool aff_add_scaled(AffForm* out, const AffForm* a, long ka,
                           const AffForm* b, long kb) {
    AffForm ta = *a;
    AffForm tb = *b;
    if (!aff_scale(&ta, ka) || !aff_scale(&tb, kb)) {
        return false;
    }
    return aff_combine(out, &ta, &tb, 1);
}

static bool aff_prove_ge0(AffForm f, AffForm* assumps, int nassump) {
    for (int round = 0; round < 16; round++) {
        long lb;
        if (aff_lower_bound(&f, &lb) && lb >= 0) {
            return true;
        }
        // まだ示せていない原子を、仮定を使って1つ消す。仮定
        // A >= 0 の原子 x の係数 b と対象の係数 a が同符号なら、
        // f := |b|*f - a*sign(b)*A で x が消え、f >= 0 の判定は
        // 保存される
        bool progressed = false;
        for (int i = 0; i < f.n && !progressed; i++) {
            long a = f.coeff[i];
            if (a == 0) {
                continue;
            }
            for (int j = 0; j < nassump && !progressed; j++) {
                for (int k = 0; k < assumps[j].n; k++) {
                    if (!aff_atom_eq(&f.atoms[i], &assumps[j].atoms[k])) {
                        continue;
                    }
                    long b = assumps[j].coeff[k];
                    if (b == 0 || (a > 0) != (b > 0)) {
                        continue;
                    }
                    if (a == LONG_MIN || b == LONG_MIN) {
                        // 符号反転があふれるため、この仮定では消せない
                        continue;
                    }
                    long ab = b > 0 ? b : -b;
                    long sgn = b > 0 ? 1 : -1;
                    long nsg;
                    if (__builtin_mul_overflow(-a, sgn, &nsg)) {
                        continue;
                    }
                    AffForm nf;
                    if (!aff_add_scaled(&nf, &f, ab, &assumps[j], nsg)) {
                        continue;
                    }
                    // x が消えていることの確認（数え違いの保険）
                    bool gone = true;
                    for (int m = 0; m < nf.n; m++) {
                        if (aff_atom_eq(&nf.atoms[m], &f.atoms[i])) {
                            gone = false;
                        }
                    }
                    if (!gone) {
                        continue;
                    }
                    f = nf;
                    progressed = true;
                }
            }
        }
        if (!progressed) {
            return false;
        }
    }
    return false;
}

// ---- 変数の集合（安定性走査とエスケープ集合で使う） ----
typedef struct {
    RpKey* v;
    int n;
    int cap;
} RpKeySet;

static void rp_keyset_add(RpKeySet* s, const RpKey* key) {
    for (int i = 0; i < s->n; i++) {
        if (rp_key_eq(&s->v[i], key)) {
            return;
        }
    }
    if (s->n >= s->cap) {
        s->cap = s->cap ? s->cap * 2 : 16;
        s->v = realloc(s->v, sizeof(RpKey) * s->cap);
    }
    s->v[s->n++] = *key;
}

static bool rp_keyset_has(const RpKeySet* s, const RpKey* key) {
    for (int i = 0; i < s->n; i++) {
        if (rp_key_eq(&s->v[i], key)) {
            return true;
        }
    }
    return false;
}

// ---- エスケープ集合（関数の中でアドレスを取られた変数） ----
// `&a` のようにアドレスが作られると、そのアドレスが利用者コード
// へ渡った後に、ポインタ経由で a が書き換えられうる。アドレスを
// 取る文と使う文が離れているため、文単位の副作用要約では捕捉
// できない。そのため関数ごとに本体全体を先行走査して集めておき
// （流れ非依存・単調）、利用者呼び出しのたびに、この集合に入っ
// た変数の事実（値・長さとも）を落とす。rw 借用の引数包み
// （borrow_addr の OP_ADDR）もアドレスが利用者コードへ渡る点で
// 同じに扱う。step 101 の汚染解析は解放の可否のためのもので、
// こちらは事実の無効化専用に別に持つ（実行順も後段解析の方が先）
static RpKeySet rp_escaped;
static int rp_param_bytes;

static void rp_scan_escaped(Node* e) {
    if (!e || e->kind == ND_LAMBDA) {
        return;
    }
    if (e->kind == ND_UNARY && e->op.unop == OP_ADDR) {
        Node* root = place_root(e->left_child);
        if (root && (root->kind == ND_LVAR || root->kind == ND_GVAR)) {
            RpKey k = rp_key_of_node(root);
            rp_keyset_add(&rp_escaped, &k);
        }
    }
    rp_scan_escaped(e->left_child);
    rp_scan_escaped(e->right_child);
    rp_scan_escaped(e->cond);
    rp_scan_escaped(e->then);
    rp_scan_escaped(e->els);
    rp_scan_escaped(e->init);
    rp_scan_escaped(e->inc);
    rp_scan_escaped(e->body);
    rp_scan_escaped(e->args);
    rp_scan_escaped(e->drop_frees);
    rp_scan_escaped(e->next);
}

// ---- 式の副作用の要約（証明の無効化と、文内での証明の抑止に使う） ----
#define RP_MAX_TOUCH 32
typedef struct {
    bool clear_all;       // デリファレンスへの書き込み等、対象を特定できない変更
    bool drops_globals;   // 利用者定義関数の呼び出し（グローバルが変わりうる）
    RpKey vars[RP_MAX_TOUCH];   // 値・長さとも変わりうる変数
    int nvars;
    RpKey lens[RP_MAX_TOUCH];   // 長さだけ変わりうる変数（append の根）
    int nlens;
    RpKey appends[RP_MAX_TOUCH];  // 変数そのものへの append（長さが +1 ずつ増える）
    int nappends;
} RpEffects;

static void rp_touch(RpKey* arr, int* n, const RpKey* key) {
    for (int i = 0; i < *n; i++) {
        if (rp_key_eq(&arr[i], key)) {
            return;
        }
    }
    if (*n < RP_MAX_TOUCH) {
        arr[(*n)++] = *key;
    }
}

static bool rp_touched(const RpKey* arr, int n, const RpKey* key) {
    for (int i = 0; i < n; i++) {
        if (rp_key_eq(&arr[i], key)) {
            return true;
        }
    }
    return false;
}

// append の対象を記録する。同じ変数への append が複数回あれば
// その回数だけ長さが増えるため、重複を除かずに積む。追跡しき
// れない場合は、対象を特定できない変更として全て落とす側に倒す
static void rp_touch_append(RpEffects* eff, const RpKey* key) {
    if (eff->nappends < RP_MAX_TOUCH) {
        eff->appends[eff->nappends++] = *key;
        return;
    }
    eff->clear_all = true;
}

// 式の中に関数値（ラムダ・関数参照）が現れるか。prelude の関数へ
// コールバックとして渡ると、利用者のコードが呼ばれるため
static bool rp_has_fnvalue(Node* e) {
    if (!e || e->kind == ND_LAMBDA) {
        return e && e->kind == ND_LAMBDA;
    }
    if (e->kind == ND_FUNCREF) {
        return true;
    }
    return rp_has_fnvalue(e->left_child) || rp_has_fnvalue(e->right_child)
        || rp_has_fnvalue(e->cond) || rp_has_fnvalue(e->then)
        || rp_has_fnvalue(e->els) || rp_has_fnvalue(e->init)
        || rp_has_fnvalue(e->inc) || rp_has_fnvalue(e->body)
        || rp_has_fnvalue(e->args) || rp_has_fnvalue(e->drop_frees);
}

// 呼び出しが「利用者のコードを実行しうる」か。利用者定義の関数・
// メソッド、関数値経由、解決できていない呼び出し、関数値を引数に
// 含む呼び出しが該当する
static bool rp_call_is_user(Node* e) {
    if (e->kind == ND_VCALL) {
        return true;
    }
    if (e->builtin) {
        return false;
    }
    if (!e->func) {
        // func が未解決の呼び出しが検査を通るのは、extern
        // ホワイトリスト（libc とテスト用ヘルパー）と、型検査が
        // 作る prelude 呼び出し（print の __println 化、ゼロ値の
        // 工場など）だけ。codegen は名前で解決するため、こちらも
        // 名前で引き、同名の利用者定義があれば利用者側に倒す
        if (e->kind == ND_FUNCALL) {
            if (find_extern(e->name, e->len)) {
                return false;
            }
            bool found = false;
            bool user = false;
            for (Function* fn = functions; fn; fn = fn->next) {
                if (!fn->klass && fn->len == e->len
                        && !memcmp(fn->name, e->name, e->len)) {
                    found = true;
                    if (!fn->from_prelude) {
                        user = true;
                    }
                }
            }
            if (found) {
                return user;
            }
        }
        return true;
    }
    if (!e->func->from_prelude) {
        return true;
    }
    return rp_has_fnvalue(e->left_child) || rp_has_fnvalue(e->args);
}

static void rp_scan_expr(Node* e, RpEffects* eff);

// 引数の並び（next の連鎖）を走査する
static void rp_scan_args(Node* a, RpEffects* eff) {
    for (; a; a = a->next) {
        rp_scan_expr(a, eff);
    }
}

// 文1つ分の式部品を走査する（mark 側と対の形）
static void rp_scan_stmt_parts(Node* s, RpEffects* eff) {
    if (!s) {
        return;
    }
    switch (s->kind) {
    case ND_BLOCK:
        for (Node* t = s->body; t; t = t->next) {
            rp_scan_stmt_parts(t, eff);
        }
        for (Node* t = s->drop_frees; t; t = t->next) {
            rp_scan_stmt_parts(t, eff);
        }
        return;
    case ND_IF:
        rp_scan_expr(s->cond, eff);
        rp_scan_stmt_parts(s->then, eff);
        rp_scan_stmt_parts(s->els, eff);
        return;
    case ND_WHILE:
    case ND_FOR:
        rp_scan_expr(s->cond, eff);
        rp_scan_expr(s->init, eff);
        return;
    case ND_ASSIGN:
        rp_scan_expr(s->right_child, eff);
        if (s->left_child && s->left_child->kind != ND_LVAR
                && s->left_child->kind != ND_GVAR) {
            rp_scan_expr(s->left_child, eff);
        }
        return;
    case ND_APPEND:
        rp_scan_expr(s, eff);
        return;
    default:
        rp_scan_expr(s, eff);
        return;
    }
}

// 式木の副作用を要約する。文の境界（if / while の本体側）は
// 越えず、式の中のブロック式の内部文までは降りる
static void rp_scan_expr(Node* e, RpEffects* eff) {
    if (!e || e->kind == ND_LAMBDA) {
        return;
    }
    switch (e->kind) {
    case ND_CONDITIONAL:
        rp_scan_expr(e->cond, eff);
        rp_scan_expr(e->then, eff);
        rp_scan_expr(e->els, eff);
        return;
    case ND_IF:
    case ND_WHILE:
    case ND_FOR:
        // 文の境界: 条件側だけを見る（本体側は文として別に処理する）
        rp_scan_expr(e->cond, eff);
        rp_scan_expr(e->init, eff);
        return;
    case ND_BLOCK:
        for (Node* t = e->body; t; t = t->next) {
            rp_scan_stmt_parts(t, eff);
        }
        for (Node* t = e->drop_frees; t; t = t->next) {
            rp_scan_stmt_parts(t, eff);
        }
        return;
    case ND_FUNCALL:
    case ND_MCALL:
    case ND_VCALL:
        if (rp_call_is_user(e)) {
            eff->drops_globals = true;
        }
        rp_scan_expr(e->left_child, eff);
        rp_scan_args(e->args, eff);
        return;
    case ND_UNARY:
        if (e->op.unop == OP_ADDR) {
            Node* root = place_root(e->left_child);
            if (root && (root->kind == ND_LVAR || root->kind == ND_GVAR)) {
                RpKey k = rp_key_of_node(root);
                rp_touch(eff->vars, &eff->nvars, &k);
            }
        }
        rp_scan_expr(e->left_child, eff);
        return;
    case ND_APPEND: {
        Node* t = e->left_child;
        if (t && (t->kind == ND_LVAR || t->kind == ND_GVAR)) {
            // 変数そのものへの append: 長さが +1 される。事実の
            // 転送は rp_apply_effects が行う（効果の適用前に長さ
            // 事実が落ちていても転送できるよう、対象を記録する）
            RpKey k = rp_key_of_node(t);
            rp_touch_append(eff, &k);
        } else {
            // 要素などへの append は、根の変数自身の長さを変え
            // ない。根の長さ事実は保守的に落とすだけにする
            // （根の長さを +1 してはいけない）
            Node* root = place_root(t);
            if (root && (root->kind == ND_LVAR || root->kind == ND_GVAR)) {
                RpKey k = rp_key_of_node(root);
                rp_touch(eff->lens, &eff->nlens, &k);
            }
        }
        rp_scan_expr(e->left_child, eff);
        rp_scan_args(e->args, eff);
        return;
    }
    case ND_ASSIGN: {
        Node* t = e->left_child;
        if (t && (t->kind == ND_LVAR || t->kind == ND_GVAR)) {
            RpKey k = rp_key_of_node(t);
            rp_touch(eff->vars, &eff->nvars, &k);
        } else if (t && t->kind == ND_UNARY && t->op.unop == OP_DEREF) {
            eff->clear_all = true;
            rp_scan_expr(t, eff);
        } else {
            rp_scan_expr(t, eff);
        }
        rp_scan_expr(e->right_child, eff);
        return;
    }
    default:
        rp_scan_expr(e->left_child, eff);
        rp_scan_expr(e->right_child, eff);
        rp_scan_expr(e->cond, eff);
        rp_scan_expr(e->init, eff);
        rp_scan_expr(e->inc, eff);
        rp_scan_args(e->args, eff);
        return;
    }
}

// append 1回分の長さ事実の転送: 長さの形式の定数項を +1 する。
// 事実が無い・定数項が表現上限に達している場合は、長さの事実を
// 落とす（安全側）
static void rp_apply_append_transfer(RpFacts* facts, const RpKey* key) {
    int fi = rp_facts_find(facts, key, 1);
    if (fi < 0) {
        return;
    }
    AffForm nf = facts->v[fi].form;
    if (nf.c >= AFF_COEFF_MAX) {
        rp_facts_drop_len(facts, key);
        return;
    }
    nf.c += 1;
    rp_facts_drop_len(facts, key);
    rp_facts_set(facts, key, 1, &nf);
}

static void rp_apply_effects(RpFacts* facts, const RpEffects* eff) {
    if (eff->clear_all) {
        facts->n = 0;
        return;
    }
    if (eff->drops_globals) {
        rp_facts_drop_globals(facts);
        // アドレスが逃げた変数は、利用者呼び出しがポインタ経由
        // で書き換えうるため、その事実（値・長さとも）も落とす
        for (int i = 0; i < rp_escaped.n; i++) {
            rp_facts_drop_key(facts, &rp_escaped.v[i]);
        }
    }
    for (int i = 0; i < eff->nvars; i++) {
        rp_facts_drop_key(facts, &eff->vars[i]);
    }
    for (int i = 0; i < eff->nlens; i++) {
        rp_facts_drop_len(facts, &eff->lens[i]);
    }
    // append の転送は、他の無効化が済んだ後の事実に対して行う
    // （落とされた事実は転送の対象にならない）
    for (int i = 0; i < eff->nappends; i++) {
        rp_apply_append_transfer(facts, &eff->appends[i]);
    }
}

// ---- ループ本体の安定性走査 ----
// 境界式と添え字の残り部分の原子が、ループ本体の実行中に変わら
// ないことを確認するための書き込み集合
typedef struct {
    RpKeySet written;     // 値が変わりうる変数
    RpKeySet lenchanged;  // 長さが変わりうる変数
    bool deref_write;
    bool user_call;
} RpStab;

static void rp_scan_stability(Node* e, RpStab* st, const RpKey* suppress_var) {
    if (!e || e->kind == ND_LAMBDA) {
        return;
    }
    switch (e->kind) {
    case ND_ASSIGN: {
        Node* t = e->left_child;
        if (t && (t->kind == ND_LVAR || t->kind == ND_GVAR)) {
            RpKey k = rp_key_of_node(t);
            if (!suppress_var || !rp_key_eq(&k, suppress_var)) {
                rp_keyset_add(&st->written, &k);
            }
            rp_keyset_add(&st->lenchanged, &k);
        } else if (t && t->kind == ND_UNARY && t->op.unop == OP_DEREF) {
            st->deref_write = true;
        }
        break;
    }
    case ND_APPEND: {
        Node* root = place_root(e->left_child);
        if (root && (root->kind == ND_LVAR || root->kind == ND_GVAR)) {
            RpKey k = rp_key_of_node(root);
            rp_keyset_add(&st->lenchanged, &k);
        }
        break;
    }
    case ND_UNARY:
        if (e->op.unop == OP_ADDR) {
            Node* root = place_root(e->left_child);
            if (root && (root->kind == ND_LVAR || root->kind == ND_GVAR)) {
                RpKey k = rp_key_of_node(root);
                rp_keyset_add(&st->written, &k);
                rp_keyset_add(&st->lenchanged, &k);
            }
        }
        break;
    case ND_FUNCALL:
    case ND_MCALL:
    case ND_VCALL:
        if (rp_call_is_user(e)) {
            st->user_call = true;
        }
        break;
    default:
        break;
    }
    rp_scan_stability(e->left_child, st, suppress_var);
    rp_scan_stability(e->right_child, st, suppress_var);
    rp_scan_stability(e->cond, st, suppress_var);
    rp_scan_stability(e->then, st, suppress_var);
    rp_scan_stability(e->els, st, suppress_var);
    rp_scan_stability(e->init, st, suppress_var);
    rp_scan_stability(e->inc, st, suppress_var);
    rp_scan_stability(e->body, st, suppress_var);
    rp_scan_stability(e->args, st, suppress_var);
    rp_scan_stability(e->drop_frees, st, suppress_var);
    rp_scan_stability(e->next, st, suppress_var);
}

// ---- 証明の文脈（範囲ループ1つ分） ----
typedef struct RpCtx {
    AffAtom var;        // ループ変数の原子
    RpKey var_key;
    AffForm lo, hi;     // ソースの範囲の端
    bool incl;
    bool counter;
    bool var_stable;    // ループ変数自身が本体で書き換えられない
    RpStab stab;        // 本体の書き込み集合
    struct RpCtx* next;
} RpCtx;

static bool rp_atom_stable(const AffAtom* at, const RpCtx* ctx) {
    if (ctx->stab.deref_write) {
        return false;
    }
    if (aff_atom_eq(at, &ctx->var)) {
        // ループ変数自身は毎周束縛し直されるため、境界式の中の
        // 出現は入口時点の値を指さず、安定とはみなさない
        return false;
    }
    if (at->global && ctx->stab.user_call) {
        return false;
    }
    RpKey k;
    k.global = at->global;
    k.off = at->off;
    k.name = at->name;
    k.nlen = at->nlen;
    if (ctx->stab.user_call && rp_keyset_has(&rp_escaped, &k)) {
        // アドレスが逃げた変数は、本体内の利用者呼び出しが
        // ポインタ経由で書き換えうるため安定とはみなさない
        // （グローバルの原子と同じ扱い）
        return false;
    }
    if (at->kind == AFF_VAR) {
        return !rp_keyset_has(&ctx->stab.written, &k);
    }
    return !rp_keyset_has(&ctx->stab.lenchanged, &k);
}

static bool rp_form_stable(const AffForm* f, const RpCtx* ctx) {
    for (int i = 0; i < f->n; i++) {
        if (!rp_atom_stable(&f->atoms[i], ctx)) {
            return false;
        }
    }
    return true;
}

// 仮説（方向）1つ分の、ループ変数の値域と前提
typedef struct {
    AffForm lo, hi;     // 値域の区間
    AffForm assump;     // 0 以上と仮定してよい形式（方向と非空）
} RpHyp;

// fassump は、境界の原子についての地点の事実（等式の両向き）で、
// 方向の絞り込みにだけ使う。境界の原子は本体で安定していること
// が呼び出し側で確認済みのため、入口時点の値についての事実と
// して使える
static int rp_hypotheses(const RpCtx* ctx, RpHyp* hyps,
                         AffForm* fassump, int nfassump) {
    AffForm d, one;
    aff_const(&one, 1);
    if (!aff_combine(&d, &ctx->hi, &ctx->lo, -1)) {
        return 0;
    }
    if (ctx->counter) {
        // カウンタ形は上昇で確定。前提は「本体が実行されるなら
        // hi - lo >= 1」
        hyps[0].lo = ctx->lo;
        if (!aff_combine(&hyps[0].hi, &ctx->hi, &one, -1)) {
            return 0;
        }
        if (!aff_combine(&hyps[0].assump, &d, &one, -1)) {
            return 0;
        }
        return 1;
    }
    AffForm negd, negd1;
    negd = d;
    if (!aff_scale(&negd, -1) || !aff_combine(&negd1, &negd, &one, -1)) {
        return 0;
    }
    bool asc_only = aff_prove_ge0(d, fassump, nfassump);
    bool desc_only = aff_prove_ge0(negd1, fassump, nfassump);
    int n = 0;
    if (!desc_only) {
        hyps[n].lo = ctx->lo;
        if (ctx->incl) {
            hyps[n].hi = ctx->hi;
            hyps[n].assump = d;
        } else {
            if (!aff_combine(&hyps[n].hi, &ctx->hi, &one, -1)) {
                return 0;
            }
            if (!aff_combine(&hyps[n].assump, &d, &one, -1)) {
                return 0;
            }
        }
        n++;
    }
    if (!asc_only) {
        if (ctx->incl) {
            hyps[n].lo = ctx->hi;
            hyps[n].hi = ctx->lo;
            hyps[n].assump = negd;
        } else {
            // 降順の排他範囲は [hi, lo - 1]（特殊化の実測による。
            // 値の集合は昇順の [hi, lo) を逆転したもの）
            hyps[n].lo = ctx->hi;
            if (!aff_combine(&hyps[n].hi, &ctx->lo, &one, -1)) {
                return 0;
            }
            hyps[n].assump = negd1;
        }
        n++;
    }
    return n;
}

// 0 <= i < a.len のとき、i - a.len の正規化結果は i、
// i - 1 は -1..a.len-2 に収まる。長さが不変のローカル配列に限る。
static bool rp_try_wrapped_index(Node* node, const RpKey* key, const RpCtx* ctx) {
    if (key->global || key->off <= rp_param_bytes
            || ctx->var_key.global || ctx->var_key.off <= rp_param_bytes
            || rp_keyset_has(&rp_escaped, key)
            || rp_keyset_has(&rp_escaped, &ctx->var_key)
            || ctx->incl || ctx->lo.n != 0 || ctx->lo.c != 0
            || ctx->hi.n != 1 || ctx->hi.c != 0 || ctx->hi.coeff[0] != 1) {
        return false;
    }
    AffAtom len = rp_len_atom(key);
    if (!aff_atom_eq(&ctx->hi.atoms[0], &len) || !rp_atom_stable(&len, ctx)) {
        return false;
    }
    Node* index = node->right_child;
    if (index->kind != ND_BINOP || index->op.binop != OP_SUB
            || index->left_child->kind != ND_LVAR
            || index->left_child->offset != ctx->var_key.off) {
        return false;
    }
    Node* sub = index->right_child;
    if (sub->kind == ND_LEN && sub->left_child->kind == ND_LVAR
            && sub->left_child->offset == key->off) {
        node->right_child = index->left_child;
        node->idx_trusted = true;
        return true;
    }
    long value;
    if (const_int_value(sub, &value) && value == 1) {
        node->idx_normalize_only = true;
        return true;
    }
    return false;
}

// 添え字1つ分の証明を試す。trusted 化できれば印を付け、常に
// 範囲外だと示せれば位置つきエラーにする
static void rp_try_prove(Node* node, const RpFacts* facts, const RpCtx* ctxs,
                         const RpEffects* guard) {
    if (node->idx_trusted || node->idx_normalize_only) {
        return;
    }
    Node* base = node->left_child;
    if (!base || !base->type || base->type->kind != TY_ARRAY) {
        return;
    }
    if (base->kind != ND_LVAR && base->kind != ND_GVAR) {
        return;
    }
    RpKey key = rp_key_of_node(base);
    // 文の中に、この配列を変えうる式が同居している場合は、その
    // 文の添え字は地点の事実で判定しない（評価順の不確定さ回避）
    if (guard->clear_all
            || (key.global && guard->drops_globals)
            || (guard->drops_globals && rp_keyset_has(&rp_escaped, &key))
            || rp_touched(guard->vars, guard->nvars, &key)
            || rp_touched(guard->lens, guard->nlens, &key)
            || rp_touched(guard->appends, guard->nappends, &key)) {
        return;
    }
    for (const RpCtx* ctx = ctxs; ctx; ctx = ctx->next) {
        if (ctx->var_stable && rp_try_wrapped_index(node, &key, ctx)) {
            return;
        }
    }

    AffForm lenf;
    int fi = rp_facts_find(facts, &key, 1);
    bool have_fact = fi >= 0;
    if (have_fact) {
        lenf = facts->v[fi].form;
    } else {
        AffAtom la = rp_len_atom(&key);
        aff_const(&lenf, 0);
        if (!aff_add_term(&lenf, &la, 1)) {
            return;
        }
    }
    // 長さの事実は等式なので、両向きを仮定として証明器に渡す
    // （境界式に出る長さの原子と、事実の形式を結びつけるため）
    AffForm len_assumps[2];
    int n_len_assump = 0;
    if (have_fact) {
        AffForm laf;
        AffAtom la = rp_len_atom(&key);
        aff_const(&laf, 0);
        if (aff_add_term(&laf, &la, 1)) {
            if (aff_combine(&len_assumps[0], &lenf, &laf, -1)
                    && aff_combine(&len_assumps[1], &laf, &lenf, -1)) {
                n_len_assump = 2;
            }
        }
    }
    AffForm lenm1, negl;
    {
        AffForm one;
        aff_const(&one, 1);
        if (!aff_combine(&lenm1, &lenf, &one, -1)) {
            return;
        }
        negl = lenf;
        if (!aff_scale(&negl, -1)) {
            return;
        }
    }
    // 方向の絞り込み用に、地点の事実を等式の両向きの仮定へ
    // 直しておく（上限を超えた分は絞り込みを諦めるだけで安全）
    AffForm fassump[32];
    int nfassump = 0;
    for (int i = 0; i < facts->n && nfassump + 2 <= 32; i++) {
        AffAtom at = facts->v[i].kind == 0
            ? rp_var_atom(&facts->v[i].key) : rp_len_atom(&facts->v[i].key);
        AffForm af;
        aff_const(&af, 0);
        if (!aff_add_term(&af, &at, 1)) {
            continue;
        }
        if (aff_combine(&fassump[nfassump], &af, &facts->v[i].form, -1)
                && aff_combine(&fassump[nfassump + 1], &facts->v[i].form,
                               &af, -1)) {
            nfassump += 2;
        }
    }
    for (const RpCtx* ctx = ctxs; ctx; ctx = ctx->next) {
        if (!ctx->var_stable) {
            continue;
        }
        AffForm idxf;
        if (!aff_form_of_expr(node->right_child, &idxf)) {
            continue;
        }
        // 添え字 = ループ変数 × 1 + 残り、の形だけを対象にする
        long vc = 0;
        for (int i = 0; i < idxf.n; i++) {
            if (aff_atom_eq(&idxf.atoms[i], &ctx->var)) {
                vc = idxf.coeff[i];
            }
        }
        if (vc != 1) {
            continue;
        }
        AffForm rest = idxf;
        {
            AffForm vf;
            aff_const(&vf, 0);
            if (!aff_add_term(&vf, &ctx->var, 1)) {
                continue;
            }
            if (!aff_combine(&rest, &idxf, &vf, -1)) {
                continue;
            }
        }
        // 範囲の端の原子は、ループ入口時点の値を指すため、本体で
        // 安定していること（残りと長さの原子は地点の値なので不要）
        if (!rp_form_stable(&ctx->lo, ctx) || !rp_form_stable(&ctx->hi, ctx)) {
            continue;
        }
        RpHyp hyps[2];
        int nh = rp_hypotheses(ctx, hyps, fassump, nfassump);
        if (nh <= 0) {
            continue;
        }
        bool all_trusted = true;
        bool all_disjoint = true;
        for (int h = 0; h < nh; h++) {
            AffForm ilo, ihi, claim;
            AffForm asm_[3];
            asm_[0] = hyps[h].assump;
            asm_[1] = len_assumps[0];
            asm_[2] = len_assumps[1];
            int nasm_ = 1 + n_len_assump;
            if (!aff_combine(&ilo, &hyps[h].lo, &rest, 1)
                    || !aff_combine(&ihi, &hyps[h].hi, &rest, 1)) {
                all_trusted = false;
                all_disjoint = false;
                break;
            }
            // 上限: idx_hi <= len - 1
            bool up = aff_combine(&claim, &lenm1, &ihi, -1)
                && aff_prove_ge0(claim, asm_, nasm_);
            // 下限: idx_lo >= 0。負の添え字は許可範囲（-len から）
            // でも、idx_trusted は正規化（長さを足す処理）まで
            // 省いてしまうため、trusted にできるのは 0 以上の
            // 範囲だけ。負になりうる形は実行時確認を残す
            bool low = aff_prove_ge0(ilo, asm_, nasm_);
            if (!(up && low)) {
                all_trusted = false;
            }
            // 完全な範囲外: idx_lo >= len、または idx_hi < -len。
            // ただしこの方向が1回も実行されない可能性を排除でき
            // なければエラーにはしない（空の範囲のループは正当な
            // 形で、本体が動かなければ添え字も評価されない）。
            // 方向の前提（assump >= 0 が、その方向で1回以上実行
            // されることと等価）が、長さの事実だけで示せる場合に
            // 限って「完全に範囲外」と数える
            bool dis = false;
            if (!aff_prove_ge0(hyps[h].assump, len_assumps, n_len_assump)) {
                all_disjoint = false;
                continue;
            }
            if (aff_combine(&claim, &ilo, &lenf, -1)
                    && aff_prove_ge0(claim, asm_, nasm_)) {
                dis = true;
            }
            if (!dis) {
                // idx_hi < -len ⟺ -len - 1 - idx_hi >= 0
                AffForm neg1 = negl;
                neg1.c -= 1;
                if (aff_combine(&claim, &neg1, &ihi, -1)
                        && aff_prove_ge0(claim, asm_, nasm_)) {
                    dis = true;
                }
            }
            if (!dis) {
                all_disjoint = false;
            }
        }
        if (all_trusted) {
            node->idx_trusted = true;
            return;
        }
        if (all_disjoint) {
            error_node(node->right_child,
                "添え字は常に対象の範囲外です（使えるのは-長さから長さ-1までです）");
            return;
        }
    }
}

// ---- 添え字への印付けの歩行 ----
// 事実は文の開始時点のものを凍結して使う。文の境界（if / while
// の本体側）は越えず、式の中のブロック式の内部文までは降りる
static void rp_mark_expr(Node* e, const RpFacts* facts, const RpCtx* ctxs,
                         const RpEffects* guard);
static void rp_mark_args(Node* a, const RpFacts* facts, const RpCtx* ctxs,
                         const RpEffects* guard) {
    for (; a; a = a->next) {
        rp_mark_expr(a, facts, ctxs, guard);
    }
}

static void rp_mark_stmt_parts(Node* s, const RpFacts* facts,
                               const RpCtx* ctxs, const RpEffects* guard) {
    if (!s) {
        return;
    }
    switch (s->kind) {
    case ND_BLOCK:
        for (Node* t = s->body; t; t = t->next) {
            rp_mark_stmt_parts(t, facts, ctxs, guard);
        }
        for (Node* t = s->drop_frees; t; t = t->next) {
            rp_mark_stmt_parts(t, facts, ctxs, guard);
        }
        return;
    case ND_IF:
        rp_mark_expr(s->cond, facts, ctxs, guard);
        rp_mark_stmt_parts(s->then, facts, ctxs, guard);
        rp_mark_stmt_parts(s->els, facts, ctxs, guard);
        return;
    case ND_WHILE:
    case ND_FOR:
        rp_mark_expr(s->cond, facts, ctxs, guard);
        rp_mark_expr(s->init, facts, ctxs, guard);
        return;
    case ND_ASSIGN:
        rp_mark_expr(s->right_child, facts, ctxs, guard);
        if (s->left_child && s->left_child->kind != ND_LVAR
                && s->left_child->kind != ND_GVAR) {
            rp_mark_expr(s->left_child, facts, ctxs, guard);
        }
        return;
    case ND_APPEND:
        rp_mark_expr(s->left_child, facts, ctxs, guard);
        rp_mark_args(s->args, facts, ctxs, guard);
        return;
    default:
        rp_mark_expr(s, facts, ctxs, guard);
        return;
    }
}

static void rp_mark_expr(Node* e, const RpFacts* facts, const RpCtx* ctxs,
                         const RpEffects* guard) {
    if (!e || e->kind == ND_LAMBDA) {
        return;
    }
    switch (e->kind) {
    case ND_IF:
    case ND_WHILE:
    case ND_FOR:
        // 文の境界は越えない（本体側は文の歩行が扱う）
        return;
    case ND_BLOCK:
        for (Node* t = e->body; t; t = t->next) {
            rp_mark_stmt_parts(t, facts, ctxs, guard);
        }
        for (Node* t = e->drop_frees; t; t = t->next) {
            rp_mark_stmt_parts(t, facts, ctxs, guard);
        }
        return;
    case ND_INDEX:
        rp_try_prove(e, facts, ctxs, guard);
        rp_mark_expr(e->left_child, facts, ctxs, guard);
        rp_mark_expr(e->right_child, facts, ctxs, guard);
        return;
    default:
        rp_mark_expr(e->left_child, facts, ctxs, guard);
        rp_mark_expr(e->right_child, facts, ctxs, guard);
        rp_mark_expr(e->cond, facts, ctxs, guard);
        rp_mark_expr(e->init, facts, ctxs, guard);
        rp_mark_expr(e->inc, facts, ctxs, guard);
        rp_mark_args(e->args, facts, ctxs, guard);
        return;
    }
}

// ---- 代入・append の事実の転送 ----
// 配列式の長さの形式。束縛コピーは透過し、リテラル・[fill; n]・
// 変数（事実か長さの原子）・繰り返し（__mul__）・連結（__add__）
// を扱う
static bool rp_len_form_of_rhs(Node* rhs, const RpFacts* facts, AffForm* out) {
    while (rhs && rhs->kind == ND_COPY) {
        rhs = rhs->left_child;
    }
    if (!rhs) {
        return false;
    }
    switch (rhs->kind) {
    case ND_ARRAY:
        aff_const(out, rhs->array_len);
        return true;
    case ND_NEWARRAY:
        return aff_form_of_expr(rhs->right_child, out);
    case ND_LVAR:
    case ND_GVAR: {
        RpKey key = rp_key_of_node(rhs);
        int fi = rp_facts_find(facts, &key, 1);
        if (fi >= 0) {
            *out = facts->v[fi].form;
            return true;
        }
        AffAtom la = rp_len_atom(&key);
        aff_const(out, 0);
        return aff_add_term(out, &la, 1);
    }
    case ND_MCALL: {
        if (!rhs->func || !rhs->left_child || !rhs->left_child->type
                || rhs->left_child->type->kind != TY_ARRAY) {
            return false;
        }
        if (rhs->func->len == 7 && !memcmp(rhs->func->name, "__mul__", 7)) {
            // len(受け手 * k) = len(受け手) * k。片方が定数の場合だけ
            AffForm lf, af;
            if (!rp_len_form_of_rhs(rhs->left_child, facts, &lf)
                    || !rhs->args || rhs->args->next
                    || !aff_form_of_expr(rhs->args, &af)) {
                return false;
            }
            if (af.n == 0) {
                *out = lf;
                return aff_scale(out, af.c);
            }
            if (lf.n == 0) {
                *out = af;
                return aff_scale(out, lf.c);
            }
            return false;
        }
        if (rhs->func->len == 7 && !memcmp(rhs->func->name, "__add__", 7)) {
            AffForm lf, af;
            if (!rp_len_form_of_rhs(rhs->left_child, facts, &lf)
                    || !rhs->args || rhs->args->next
                    || !rp_len_form_of_rhs(rhs->args, facts, &af)) {
                return false;
            }
            return aff_combine(out, &lf, &af, 1);
        }
        return false;
    }
    default:
        return false;
    }
}

// 形式の中の対象変数自身の原子（値・長さ）を、代入前の事実で
// 置き換える。`x = x + 1` や `a = a` のように右辺が対象自身を
// 含む形でも、事実を落とさずに引き継ぐため。対象の事実が無い
// 原子が残る場合は false（その事実は作れない）
static bool rp_subst_key(AffForm* f, const RpFacts* facts, const RpKey* key) {
    AffAtom va = rp_var_atom(key);
    AffAtom la = rp_len_atom(key);
    if (!aff_mentions(f, &va) && !aff_mentions(f, &la)) {
        return true;
    }
    AffForm out;
    aff_const(&out, f->c);
    for (int i = 0; i < f->n; i++) {
        int kind = -1;
        if (aff_atom_eq(&f->atoms[i], &va)) {
            kind = 0;
        } else if (aff_atom_eq(&f->atoms[i], &la)) {
            kind = 1;
        }
        if (kind < 0) {
            if (!aff_add_term(&out, &f->atoms[i], f->coeff[i])) {
                return false;
            }
            continue;
        }
        int fi = rp_facts_find(facts, key, kind);
        if (fi < 0) {
            return false;
        }
        AffForm sub = facts->v[fi].form;
        if (!aff_scale(&sub, f->coeff[i])
                || !aff_combine(&out, &out, &sub, 1)) {
            return false;
        }
    }
    *f = out;
    return true;
}

static void rp_transfer_assign(Node* stmt, RpFacts* facts) {
    Node* target = stmt->left_child;
    Node* rhs = stmt->right_child;
    if (!target) {
        return;
    }
    if (target->kind == ND_LVAR || target->kind == ND_GVAR) {
        RpKey key = rp_key_of_node(target);
        // 右辺の形式は代入前の事実で作り、対象自身の原子は代入前
        // の事実で置き換えてから、対象の事実を落として登録する
        // （先に落とすと `a = a` や `x = x + 1` で事実が消える）
        bool have = false;
        int kind = -1;
        AffForm f;
        if (rhs && rhs->type) {
            if (rhs->type->kind == TY_INT) {
                kind = 0;
                have = aff_form_of_expr(rhs, &f);
            } else if (rhs->type->kind == TY_ARRAY) {
                kind = 1;
                have = rp_len_form_of_rhs(rhs, facts, &f);
            }
        }
        if (have && !rp_subst_key(&f, facts, &key)) {
            have = false;
        }
        rp_facts_drop_key(facts, &key);
        if (have) {
            rp_facts_set(facts, &key, kind, &f);
        }
        return;
    }
    if (target->kind == ND_UNARY && target->op.unop == OP_DEREF) {
        // デリファレンスへの書き込みは、どの変数を指すか静的には
        // 分からないため、全ての事実を落とす
        facts->n = 0;
        return;
    }
    // 添え字・フィールドへの書き込みは、根の変数の長さを変えない
}

// append の事実の転送は rp_apply_effects 内で行う（文位置・
// 式位置のどちらの append も、効果の要約に記録された対象へ
// 一律に効かせるため）

// ---- 文の歩行（事実の伝播と印付け） ----
static void rp_walk_stmt(Node* stmt, RpFacts* facts, RpCtx* ctxs, bool mark);
static void rp_walk_stmts(Node* chain, RpFacts* facts, RpCtx* ctxs, bool mark) {
    for (Node* s = chain; s; s = s->next) {
        rp_walk_stmt(s, facts, ctxs, mark);
    }
}

static void rp_loop(Node* stmt, RpFacts* facts, RpCtx* ctxs, bool mark) {
    // ループ先頭の事実の不動点を求める（本体の実行で保たれる
    // 事実だけが、先頭の事実として使える）
    RpFacts head;
    rp_facts_copy(&head, facts);
    for (;;) {
        RpFacts bf;
        rp_facts_copy(&bf, &head);
        RpEffects ceff = { 0 };
        rp_scan_expr(stmt->cond, &ceff);
        rp_apply_effects(&bf, &ceff);
        rp_walk_stmt(stmt->then, &bf, ctxs, false);
        RpFacts nh;
        rp_facts_meet(&nh, facts, &bf);
        rp_facts_dispose(&bf);
        if (rp_facts_eq(&nh, &head)) {
            rp_facts_dispose(&nh);
            break;
        }
        rp_facts_dispose(&head);
        head = nh;
    }
    // 確定した先頭の事実で、本体を印付けしながら歩く
    RpEffects ceff = { 0 };
    rp_scan_expr(stmt->cond, &ceff);
    if (mark) {
        rp_mark_expr(stmt->cond, &head, ctxs, &ceff);
    }
    RpFacts bf;
    rp_facts_copy(&bf, &head);
    rp_apply_effects(&bf, &ceff);
    RpCtx ctx;
    RpCtx* inner = ctxs;
    if (stmt->rl_proof) {
        memset(&ctx, 0, sizeof(ctx));
        ctx.var.global = stmt->rl_var_global;
        ctx.var.off = stmt->rl_var_off;
        ctx.var.name = stmt->rl_var_name;
        ctx.var.nlen = stmt->rl_var_nlen;
        ctx.var.kind = AFF_VAR;
        ctx.var_key.global = stmt->rl_var_global;
        ctx.var_key.off = stmt->rl_var_off;
        ctx.var_key.name = stmt->rl_var_name;
        ctx.var_key.nlen = stmt->rl_var_nlen;
        ctx.lo = stmt->rl_lo;
        ctx.hi = stmt->rl_hi;
        ctx.incl = stmt->rl_incl;
        ctx.counter = stmt->rl_counter;
        // 安定性の走査は利用者の本体だけを対象にする。特殊化の
        // 先頭文（カウンタからの束縛と更新）は合成文なので除く
        Node* body = stmt->then;
        Node* user_body = NULL;
        if (body && body->kind == ND_BLOCK) {
            user_body = body->body ? body->body->next : NULL;
        }
        if (user_body) {
            rp_scan_stability(user_body, &ctx.stab, NULL);
            // 合成の束縛文の中のループ変数への代入は走査対象外
            // （先頭文を除いたため）。利用者の代入は別途ここで見る
            ctx.var_stable = !rp_keyset_has(&ctx.stab.written, &ctx.var_key);
        }
        if (ctx.var_stable) {
            ctx.next = ctxs;
            inner = &ctx;
        }
    }
    rp_walk_stmt(stmt->then, &bf, inner, mark);
    rp_facts_dispose(&bf);
    // ループの後: 先頭の事実がそのまま成り立つ（0回実行も含む）
    rp_facts_dispose(facts);
    *facts = head;
    rp_apply_effects(facts, &ceff);
    if (stmt->rl_proof) {
        free(ctx.stab.written.v);
        free(ctx.stab.lenchanged.v);
    }
}

static void rp_walk_stmt(Node* stmt, RpFacts* facts, RpCtx* ctxs, bool mark) {
    if (!stmt) {
        return;
    }
    switch (stmt->kind) {
    case ND_BLOCK:
        rp_walk_stmts(stmt->body, facts, ctxs, mark);
        rp_walk_stmts(stmt->drop_frees, facts, ctxs, mark);
        return;
    case ND_IF: {
        RpEffects eff = { 0 };
        rp_scan_expr(stmt->cond, &eff);
        if (mark) {
            rp_mark_expr(stmt->cond, facts, ctxs, &eff);
        }
        rp_apply_effects(facts, &eff);
        RpFacts f1, f2, merged;
        rp_facts_copy(&f1, facts);
        rp_walk_stmt(stmt->then, &f1, ctxs, mark);
        rp_facts_copy(&f2, facts);
        if (stmt->els) {
            rp_walk_stmt(stmt->els, &f2, ctxs, mark);
        }
        rp_facts_meet(&merged, &f1, &f2);
        rp_facts_dispose(&f1);
        rp_facts_dispose(&f2);
        rp_facts_dispose(facts);
        *facts = merged;
        return;
    }
    case ND_WHILE:
        rp_loop(stmt, facts, ctxs, mark);
        return;
    case ND_FOR:
        // 書き換え漏れ（プロトコル不成立で診断済みの形）。事実は
        // 保守的に全て落とす
        rp_walk_stmt(stmt->then, facts, ctxs, mark);
        rp_walk_stmt(stmt->els, facts, ctxs, mark);
        facts->n = 0;
        return;
    case ND_RETURN: {
        RpEffects eff = { 0 };
        rp_scan_expr(stmt->left_child, &eff);
        if (mark) {
            rp_mark_expr(stmt->left_child, facts, ctxs, &eff);
        }
        facts->n = 0;
        return;
    }
    case ND_BREAK:
    case ND_CONTINUE:
        return;
    case ND_ASSIGN: {
        RpEffects eff = { 0 };
        rp_scan_expr(stmt->right_child, &eff);
        Node* target = stmt->left_child;
        if (target && target->kind != ND_LVAR && target->kind != ND_GVAR) {
            rp_scan_expr(target, &eff);
        }
        if (mark) {
            rp_mark_expr(stmt->right_child, facts, ctxs, &eff);
            if (target && target->kind != ND_LVAR && target->kind != ND_GVAR) {
                rp_mark_expr(target, facts, ctxs, &eff);
            }
        }
        rp_apply_effects(facts, &eff);
        rp_transfer_assign(stmt, facts);
        return;
    }
    case ND_APPEND: {
        RpEffects eff = { 0 };
        rp_scan_expr(stmt, &eff);
        if (mark) {
            rp_mark_expr(stmt, facts, ctxs, &eff);
        }
        rp_apply_effects(facts, &eff);
        return;
    }
    default: {
        RpEffects eff = { 0 };
        rp_scan_stmt_parts(stmt, &eff);
        if (mark) {
            rp_mark_stmt_parts(stmt, facts, ctxs, &eff);
        }
        rp_apply_effects(facts, &eff);
        return;
    }
    }
}

// 値域証明の入口: 検査済みの関数ごとに本体を歩く。本体検査が
// 全て終わった後（drop_analysis の直前）にだけ呼ぶ
static void range_proof_analysis(Function* prog) {
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn_body_checked(fn)) {
            continue;
        }
        // この関数の中でアドレスを取られた変数を先に集める
        rp_escaped.n = 0;
        rp_param_bytes = layout_param_area_bytes(fn->nparams);
        rp_scan_escaped(fn->body);
        RpFacts facts;
        rp_facts_init(&facts);
        rp_walk_stmts(fn->body, &facts, NULL, true);
        rp_facts_dispose(&facts);
    }
    free(rp_escaped.v);
    rp_escaped.v = NULL;
    rp_escaped.n = 0;
    rp_escaped.cap = 0;
}

// ---- step 173 fix P2: temp_offset==0 フォールバック（boundary_box）の所有追跡 ----
// 未注釈再帰や未注釈相互再帰で temp_offset == 0 のままインライン対象タプル
// 返し関数を呼ぶと、codegen の emit_receive_inline_tuple_return がヒープ箱
// （boundary_box）を確保する。その箱を型不明ローカル経由や未注釈中継関数
// 経由で返す経路でもリークしないよう、エスケープしない型不明ローカルを
// drop_cands / scope_cands へ登録し、全経路で新鮮な boundary_box を返す
// 未注釈関数に ret_boundary_box 要約を付ける

typedef struct {
    Function* fn;
    Type* types[1024];
    bool assigned[1024];
    bool bad[1024];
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
    if (slot > 0 && slot < 1024) {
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
                if (slot > 0 && slot < 1024) {
                    Type* bt = expr_boundary_box_type(n->right_child);
                    if (lhs->name && n->bind_real && !n->multi_bind && !n->multi_save
                            && !n->multi_free && !n->no_bind_copy && bt) {
                        sc->assigned[slot] = true;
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
                        || (pi >= 0 && pi < 6 && n->func->param_borrow[pi] == BORROW_NONE));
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
    memset(sc, 0, sizeof(*sc));
    sc->fn = fn;
    for (int i = 1; i <= fn->nparams && i < 1024; i++) {
        sc->bad[i] = true;
    }
    for (InlineLocal* il = fn->inline_locals; il; il = il->next) {
        bbox_mark_bad(sc, il->slot_offset);
    }
    for (DropVar* dv = fn->drop_cands; dv; dv = dv->next) {
        bbox_mark_bad(sc, dv->offset);
    }
    for (int slot = 1; slot < 1024; slot++) {
        if (is_borrow_local(fn, layout_frame_slot_offset(slot))) {
            sc->bad[slot] = true;
        }
    }
    bbox_scan_list(fn->body, sc);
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
            if (slot > 0 && slot < 1024 && rs->slots->assigned[slot]
                    && !rs->slots->bad[slot] && rs->slots->types[slot]) {
                if (!rs->found_type) rs->found_type = rs->slots->types[slot];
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
        if (slot <= 0 || slot >= 1024) continue;
        if (!sc->assigned[slot] || sc->bad[slot] || !sc->types[slot]) continue;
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
        dv->type = sc->types[slot];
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
        if (slot > 0 && slot < 1024 && sc->assigned[slot]
                && !sc->bad[slot] && sc->types[slot]) {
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
            if (!fn->klass && fn->len == 4 && !memcmp(fn->name, "main", 4)) {
                continue;
            }
            if (seq_falls_through(fn->body)) {
                continue;
            }
            BboxSlotScan sc;
            bbox_scan_function(fn, &sc);
            BboxRetScan rs = { fn, &sc, true, NULL };
            bbox_check_returns(fn->body, &rs);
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
        for (int slot = 1; slot < 1024; slot++) {
            if (!sc.assigned[slot] || sc.bad[slot] || !sc.types[slot]) {
                continue;
            }
            int off = layout_frame_slot_offset(slot);
            DropVar* dv = calloc(1, sizeof(DropVar));
            dv->offset = off;
            dv->type = sc.types[slot];
            dv->next = fn->drop_cands;
            fn->drop_cands = dv;
            any = true;
        }
        if (any) {
            walk_scope_nodes(fn->body, bbox_add_scope_cands, &sc);
            if (!tuple_inline_eligible(fn->return_type)) {
                bbox_mark_ret_moves(fn->body, &sc);
            }
        }
    }
}

static void drop_analysis(Function* prog) {
    // 状態を作り直す（同一プロセスで複数回コンパイルされても、
    // 前のソースの判定が残らないように）
    while (fn_taints) {
        FnTaint* t = fn_taints;
        fn_taints = t->next;
        while (t->slots) {
            IntSet* s = t->slots;
            t->slots = s->next;
            free(s);
        }
        free(t);
    }
    while (tainted_globals) {
        NameSet* s = tainted_globals;
        tainted_globals = s->next;
        free(s);
    }
    for (Function* fn = prog; fn; fn = fn->next) {
        fn->drop_vars = NULL;
        fn->implicit_ro_params = !spell_emit_c && fn_body_checked(fn) ? implicit_ro_params(fn) : 0;
        fn->ret_owned = false;
        fn->ret_boundary_box = NULL;
        while (fn->gen_flags) {
            GenFlagSlot* g = fn->gen_flags;
            fn->gen_flags = g->next;
            free(g);
        }
        for (int i = 0; i < 6; i++) {
            fn->param_escape[i] = false;
        }
    }
    boundary_box_analysis(prog);
    compute_summaries(prog);
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn_body_checked(fn)) {
            continue;
        }
        TaintScan ts;
        ts.fn = fn;
        taint_scan_list(fn->body, &ts);
    }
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
        // 文の一時値のドロップ（step 102 第3部）: 一時値を文頭の
        // スロット束縛へ退避する。汚染走査は元の木で済んでいる
        // ため、退避先のスロットは無条件にドロップ対象になる
        hoist_temporaries(fn);
        AnnotScan as;
        as.fn = fn;
        as.drop_slots = NULL;
        as.taints = taints;
        as.npins = 0;
        as.unpinned = 0;
        for (DropVar* dv = fn->drop_cands; dv; dv = dv->next) {
            int i = layout_param_index(dv->offset);
            if (i >= 0 && i < fn->nparams && dv->offset == layout_param_offset(i)
                    && (fn->implicit_ro_params & (1u << i))) {
                continue;
            }
            if (iset_has(taints, dv->offset) || is_borrow_local(fn, dv->offset)) {
                continue;
            }
            iset_add(&as.drop_slots, dv->offset);
            DropVar* nd = calloc(1, sizeof(DropVar));
            nd->offset = dv->offset;
            nd->type = dv->type;
            nd->next = fn->drop_vars;
            fn->drop_vars = nd;
        }
        annot_scan(fn->body, &as);
        // ブロック終了ドロップ（step 102）: 候補のうち、この関数の
        // ドロップ対象スロットに残ったものだけを、そのブロックの
        // scope_drops として確定する。汚染・借用変数の veto は
        // 終了時ドロップと同じ drop_slots の集合で効く。第3部が
        // 直接 scope_drops を付けたノード（一時値の束縛ブロック）は
        // scope_cands を持たないため、ここでは触らない
        walk_scope_nodes(fn->body, fill_scope_drop_node, &as);
        // last-use ムーブ（step 102 第4部）: 源が二度と使われない
        // ことが証明できる束縛・引数を、コピーからムーブに変える
        lastuse_scan(prog, fn, fn->body, &as);
        while (as.drop_slots) {
            IntSet* s = as.drop_slots;
            as.drop_slots = s->next;
            free(s);
        }
    }
}

// ---- step 125: クラスインスタンスの生成管理（後段解析） ----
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
    GenHolder* holder;
    GenLambdaSite* next;
};

typedef struct TempSlot TempSlot;

typedef struct GenScan GenScan;
struct GenScan {
    Function* fn;
    TempSlot* temps;
    GenHolder* holders;
    GenBind* binds;
    GenClearSite* clears;
    GenRetSite* rets;
    GenLambdaSite* lambdas;
};

// 単一エントリだけが触るグローバルの門（step 113 の昇格解析と同じ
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

// fn が他から呼ばれているか（step 113 の gp_walk と同じ走査）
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
    if (nset_has(tainted_globals, name, len)) {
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
            || (fn->len == 4 && !memcmp(fn->name, "main", 4)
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
    bool is_gen = gen_is_generation_expr(rhs);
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
            && e->type->kind == TY_CLASS) {
        if (!gen_find_local(gs, e->offset)) {
            gen_new_local(gs, e->offset, e->type);
        }
    }
    if (e->kind == ND_GVAR && e->name && e->type
            && e->type->kind == TY_CLASS) {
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
            if (!h && t->name && t->type && t->type->kind == TY_CLASS) {
                h = gen_new_local(gs, t->offset, t->type);
            }
        } else if (t->kind == ND_GVAR && t->name) {
            h = gen_find_global(gs, t->name, t->len);
            if (!h && t->type && t->type->kind == TY_CLASS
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

static TempSlot* gen_temp_find(TempSlot* list, int slot) {
    for (TempSlot* t = list; t; t = t->next) {
        if (t->slot == slot) {
            return t;
        }
    }
    return NULL;
}

// 退避束縛の候補（一時スロットへの代入）を集める
static void gen_temp_collect(Node* e, TempSlot** list) {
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
        if (!gen_temp_find(*list, slot)) {
            TempSlot* t = calloc(1, sizeof(TempSlot));
            t->slot = slot;
            t->next = *list;
            *list = t;
        }
    }
    gen_temp_collect(e->left_child, list);
    gen_temp_collect(e->right_child, list);
    gen_temp_collect(e->cond, list);
    gen_temp_collect(e->then, list);
    gen_temp_collect(e->els, list);
    gen_temp_collect(e->init, list);
    gen_temp_collect(e->inc, list);
    gen_temp_collect(e->body, list);
    gen_temp_collect(e->args, list);
    gen_temp_collect(e->next, list);
    if (e->drop_frees) {
        gen_temp_collect(e->drop_frees, list);
    }
}

// スロットの読みの位置を親ノードで判定し、保持しうる位置が
// あれば bad にする。再退避先の一時スロットは、その透過性が
// 確定してから判定するため、呼び出し側で固定点を回す
static void gen_temp_check_reads(Node* e, Node* parent, TempSlot* list) {
    if (!e) {
        return;
    }
    if (e->kind == ND_LAMBDA) {
        // 捕捉は保持（src_offset が一致するスロットは不透過）
        for (Capture* cap = e->captures; cap; cap = cap->next) {
            if (cap->src_is_env) {
                continue;
            }
            TempSlot* t = gen_temp_find(list, cap->src_offset);
            if (t) {
                t->bad = true;
            }
        }
        return;
    }
    if (e->kind == ND_LVAR) {
        TempSlot* t = gen_temp_find(list, e->offset);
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
                    TempSlot* dst = gen_temp_find(list,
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
        TempSlot* t = gen_temp_find(list, e->left_child->offset);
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
                TempSlot* dst = gen_temp_find(list,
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
            TempSlot* t = gen_temp_find(list, off);
            if (t) {
                t->bad = true;
            }
        }
    }
    gen_temp_check_reads(e->left_child, e, list);
    gen_temp_check_reads(e->right_child, e, list);
    gen_temp_check_reads(e->cond, e, list);
    gen_temp_check_reads(e->then, e, list);
    gen_temp_check_reads(e->els, e, list);
    gen_temp_check_reads(e->init, e, list);
    gen_temp_check_reads(e->inc, e, list);
    gen_temp_check_reads(e->body, e, list);
    gen_temp_check_reads(e->args, e, list);
    gen_temp_check_reads(e->next, e, list);
    if (e->drop_frees) {
        gen_temp_check_reads(e->drop_frees, e, list);
    }
}

static TempSlot* gen_transparent_temps(Function* fn) {
    TempSlot* list = NULL;
    gen_temp_collect(fn->body, &list);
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
        gen_temp_check_reads(fn->body, NULL, list);
        for (TempSlot* t = list; t; t = t->next) {
            if (t->transparent && t->bad) {
                t->transparent = false;
                changed = true;
            }
        }
    }
    return list;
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
        || e->kind == ND_IF || e->kind == ND_CONDITIONAL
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
                && gen_is_generation_expr(rhs)) {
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
                    && gs->temps
                    && gen_temp_find(gs->temps, t->offset)
                    && gen_temp_find(gs->temps, t->offset)->transparent;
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
                    && gs->temps
                    && gen_temp_find(gs->temps, t->offset)
                    && gen_temp_find(gs->temps, t->offset)->transparent;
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
                if (a->kind == ND_LVAR || a->kind == ND_GVAR) {
                    gen_bare_read(a, gs, call_addr_escapes(e, ai));
                } else if (call_addr_escapes(e, ai)
                        && gen_is_value_form(a)) {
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
        case ND_ARRAY: {
            for (Node* a = e->body; a; a = a->next) {
                gen_scan_store_value(a, gs);
            }
            return;
        }
        case ND_NEWARRAY: {
            // fill は全スロットで共有される格納（step 125 時点の
            // 意味論）なので、届いた値はエスケープとして扱う。
            // 個数側は通常の式走査（生成の読みは呼び出し側の
            // 規則で処理される）
            gen_scan_store_value(e->left_child, gs);
            gen_scan_expr(e->right_child, gs);
            return;
        }
        case ND_MINMAX: {
            for (Node* a = e->args; a; a = a->next) {
                if (a->kind == ND_LVAR || a->kind == ND_GVAR) {
                    // 結果が引数のどれかと別名になるため保守的に落とす
                    gen_bare_read(a, gs, true);
                } else {
                    gen_scan_expr(a, gs);
                }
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
            {
                for (Capture* cap = e->captures; cap; cap = cap->next) {
                    if (cap->src_is_env) {
                        continue;
                    }
                    GenHolder* h = gen_find_local(gs, cap->src_offset);
                    if (h) {
                        h->has_escape = true;
                        GenLambdaSite* s = calloc(1,
                            sizeof(GenLambdaSite));
                        s->lambda = e;
                        s->holder = h;
                        s->next = gs->lambdas;
                        gs->lambdas = s;
                    }
                }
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

// ---- 退避一時スロットの文末解放（step 125 の対象分＋step 157 修正） ----
//
// 合成した退避束縛のうち、対象スロットの読みが所有の所在を追える
// 位置に限られるものを、文末で解放する。文を ND_BLOCK で包み
// scope_drops に載せる。対象は2種類で、走査は分けてある:
//   - クラス実体の生成（check_pos_index の退避）: stash_scan。
//     読みは保持しないメソッドのレシーバ位置だけを許す
//   - タプル値の生成（step 157 の比較・文字列化・ハッシュ書き換え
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

// タプル退避専用の走査（step 157 修正）。stash_scan と違い、文の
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

// 文の並び全体を1単位とする走査（step 157 修正）: hoist が作る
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
            // ブロック単位のタプル退避の回収（step 157 修正）:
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
            // 条件式の中の退避（step 157 修正）: 条件は文の形を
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
            // 条件式の中の退避（step 157 修正）: 条件は反復のたびに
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
        }
        if (!h->has_gen_bind) {
            h->disqualified = true;
        }
    }
    // フラグの割り当て
    int cursor = fn->stack_size;
    for (GenHolder* h = gs.holders; h; h = h->next) {
        if (h->disqualified) {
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
    walk_scope_nodes(fn->body, gen_scope_drop_node, &ctx);
    // Pos 添字の一時スロット
    Node* body_holder = fn->body;
    (void)body_holder;
    gen_stash_list(&fn->body, &gs);
}

static void gen_analysis(Function* prog) {
    gen_prepare_globals(prog);
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn_body_checked(fn)) {
            continue;
        }
        gen_analysis_fn(fn);
    }
}

// ---- memo def（step 163） ----
//
// `memo def f(...)` は、引数タプル→戻り値をキャッシュするラッパーと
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

static MemoInfo* memo_info_of(Function* fn) {
    for (MemoInfo* info = memo_infos; info; info = info->next) {
        if (info->wrapper == fn) {
            return info;
        }
    }
    return NULL;
}

// キャッシュのキーに使える型か。Dict のキーと同じ条件で、タプルと
// 配列は要素を再帰的に見る（配列は内容ハッシュ・内容等価が prelude
// にあるためキーに使える）。inf は __hash__ が無く Dict のキーに
// 使えないため、ここでも不可。bool は __hash__ を持ち、等価は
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

// memo def の分解（第1段階）。再定義検査より前に走らせ、ラッパーが
// 元の名前・署名で検査対象になるようにする。連鎖の先頭が memo def
// でも壊れないよう、元のノード自体をラッパーにし、本体は複製した
// 実装ノードへ移して直後へ挿入する
static void memo_transform(Function* prog) {
    int counter = 0;
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn->memo || fn->klass || fn->is_lambda) {
            continue;
        }
        fn->memo = false;
        bool bad = false;
        for (int i = 0; i < fn->nparams && i < 6; i++) {
            if (!fn->param_types[i]) {
                fn->param_types[i] = &ty_int;
            }
            if (!memo_type_hashable(fn->param_types[i])) {
                bad = true;
                error_at_token(fn->name_tok,
                    "memo def の引数%dの型`%s`はハッシュできないため、キャッシュのキーに使えません。int・str・タプルなどハッシュ可能な型に注釈してください",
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
        }
        impl->name = impl_name;
        impl->len = (int)strlen(impl_name);
        // 合成名の関数は定義位置を持たない（LSP の定義トークンと
        // 重ならないようにする。本体内のエラー位置は各ノードの
        // トークンが持つ）
        impl->name_tok = NULL;
        impl->next = fn->next;
        fn->next = impl;
        // 元のノードはラッパーになる。本体は合成時に作る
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
            "memo def の戻り値は注釈がない場合 int として扱われますが、本体からは`%s`が返されています。`-> %s`のように戻り値の型を注釈してください",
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
                "memo def の戻り値型`%s`のゼロ値が自動で作れないため、キャッシュを作れません。戻り値の型注釈を見直してください",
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
    dtype->klass = find_class("Dict", 4);
    dtype->targs[0] = ktype;
    dtype->targs[1] = vtype;
    dtype->targ_count = 2;

    Node head;
    head.next = NULL;
    Node* cur = &head;
    // 初回だけキャッシュを構築する
    {
        Node* ctor = memo_node(ND_FUNCALL, tok);
        ctor->name = "Dict";
        ctor->len = 4;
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
    wrapper->body = memo_block(head.next, tok);
    // 合成本体の定義（キー・結果ローカルとキャッシュのグローバル）を
    // 定義収集へ足す。ラッパーの FnDefs は本体が空の時点で作られて
    // いる場合があるため、既存の集合へ直接集める
    bool found = false;
    for (FnDefs* fd = fn_defs_list; fd; fd = fd->next) {
        if (fd->fn == wrapper) {
            collect_defs_node(wrapper->body, &fd->locals);
            found = true;
            break;
        }
    }
    if (!found) {
        ensure_defs(wrapper);
    }
}

// step 173 fix P1: 全関数の本体検査完了後に、戻り型未確定のまま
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

// step 206: 本体直下の初期化が先行し、初期化と呼び出し以外に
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

void typecheck(Function* prog) {
    functions = prog;
    // step 164: 区間和の使用有無はコンパイル単位ごとに数え直す
    spell_rangesum_used = false;
    // memo def（step 163）の分解。再定義検査より前に行い、ラッパーが
    // 元の名前・署名で検査対象になるようにする
    memo_infos = NULL;
    memo_transform(prog);
    // 同名・同じ引数シグネチャの再定義を止める（step 91）。実体化で
    // 複製が増える前に、連結済みの定義だけを対象に走査する
    check_redefinitions();
    // 定義収集の状態はコンパイル単位ごとに作り直す（同一プロセスで
    // 複数回コンパイルされても、前のソースの定義が残らないように）
    while (fn_defs_list) {
        FnDefs* fd = fn_defs_list;
        fn_defs_list = fd->next;
        while (fd->locals) {
            DefName* d = fd->locals;
            fd->locals = d->next;
            free(d);
        }
        free(fd);
    }
    while (global_defs) {
        DefName* d = global_defs;
        global_defs = d->next;
        free(d);
    }
    // Drop（step 101）の借用記録もコンパイル単位ごとに作り直す
    while (borrow_vars) {
        BorrowVar* b = borrow_vars;
        borrow_vars = b->next;
        free(b);
    }
    // 未定義変数の検出（step 79）に備え、先に全関数の代入を集める。
    // グローバルはプログラム全体が対象（前方参照を許すため）
    for (Function* fn = prog; fn; fn = fn->next) {
        ensure_defs(fn);
    }
    for (FnDefs* fd = fn_defs_list; fd; fd = fd->next) {
        for (DefName* d = fd->locals; d; d = d->next) {
            if (d->input_decl && def_find(global_defs, d->name, d->len)) {
                error_input_shadow(d->tok);
            }
        }
    }
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn->klass && fn->klass->tparam_count > 0) {
            continue;
        }
        if (fn->is_lambda) {
            // ラムダ本体は、使われている場所で期待型と一緒に検査する
            continue;
        }
        if (fn->klass && fn->klass->origin) {
            // ジェネリクスの実体化メソッドは後段で、呼び出されたもの
            // だけを検査する（step 83）。実体化したクラスの全メソッドを
            // 一律に検査すると、使わないメソッドが要求する dunder
            // （例: 配列の sort が要求する要素型の `__lt__`）の不足が、
            // 無関係なメソッドの呼び出しまで失敗させてしまうため
            continue;
        }
        // memo def（step 163）: ラッパーの本体は、実装の本体を検査して
        // 戻り型が確定してから合成する。実装は直後に並んでいるため、
        // この順序で検査すると次周では検査済みとして飛ばせる
        MemoInfo* minfo = memo_info_of(fn);
        if (minfo && !minfo->synthesized) {
            if (!minfo->impl->tc_done) {
                check_function_body(minfo->impl);
                collect_wanted(minfo->impl->body);
            }
            memo_synthesize_wrapper(minfo);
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
            if (!fn->klass || !fn->klass->origin || fn->is_lambda) {
                continue;
            }
            if (!fn->tc_wanted || fn->tc_done) {
                continue;
            }
            check_function_body(fn);
            collect_wanted(fn->body);
            progress = true;
        }
    }

    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn->klass && fn->klass->tparam_count > 0) {
            continue;
        }
        // 実体化クローンのうち一度も呼ばれず本体が検査されなかった
        // `__init__` は対象外（step 83 の遅延検査の割り切りと同じ。
        // 未検査の本体では ND_MEMBER の offset が確定しておらず、
        // 流れ解析が代入を見落として誤った未初期化エラーになる。
        // step 98 と step 99 で独立に表面化した）
        if (fn->klass && fn->klass->origin && !fn->tc_done) {
            continue;
        }
        if (fn->klass && fn->len == 8 && !memcmp(fn->name, "__init__", 8)) {
            check_init(fn);
        }
    }
    // step 173 fix P1: 全関数の戻り型・グローバル型確定後に、型不明のまま
    // インライン対象タプル返し関数へ到達する経路を捕捉する
    validate_inline_unknown_paths(prog);
    // ループ変数の値域証明（step 115）: 範囲ループのメタデータと
    // 本体全体の流れが要るため、本体検査が全て終わったこの時点で
    // 行う（Drop の後段解析より前。idx_trusted の印は codegen が読む）
    range_proof_analysis(prog);
    // Drop（step 101）の後段解析: エスケープ要約・汚染判定・解放の
    // 注釈付け。本体検査が全て終わったこの時点でだけ可能
    drop_analysis(prog);
    // クラスインスタンスの生成管理（step 125）: 要約（returns_owned
    // 含む）と汚染集合が確定した後に、保持変数の所有フラグと
    // 解放の注釈を付ける
    gen_analysis(prog);
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn_body_checked(fn)) {
            analyze_vcall_bindings(fn);
        }
    }
}
