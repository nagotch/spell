// コード生成（C バックエンド、step 103）: 型検査済みの AST から C ソースを
// 標準出力へ出す。既存のアセンブリバックエンド（codegen.c）と併存する
// 第2の生成器で、意味はアセンブリ版と正確に一致させる。値セマンティクス
// （束縛コピー）、Drop の解放位置、回り込み添え字、Python 式の除算・剰余、
// 借用 for、safe index は全て前端（型検査）の注釈どおりに写すだけであり、
// このファイルは前端の判断を一切変えない。
//
// 値表現: spell の値は全て int64_t のスロットに載る。配列・クラス
// インスタンス・クロージャ組へのポインタも int64_t として保持し、
// ポインタとして使う箇所で intptr_t 経由で往復させる。
// 配列のレイアウトはアセンブリ版と完全同一（要素0へのポインタ、
// キャパシティが [-2]、長さが [-1]、要素は 64 ビット）。
//
// ローカルスロットは関数内の int64_t 配列 _f で表し、スロットのバイト
// オフセット o は _f[layout_frame_slot_index(o) - 1] に対応する
// （アセンブリ版の [rbp-o] と同じ。step 161 でレイアウト層経由）。
//
// 関数シグネチャは全て「環境ポインタ（int64_t）の隠し第1引数 + spell の
// 引数」に統一する。素の関数とメソッドは環境を使わず、直接呼び出しでは
// 0 を渡す。ラムダだけが実環境を受け取り、値経由の呼び出し（ND_VCALL）は
// 組に保存された環境をそのまま渡す。アセンブリ版は環境を r10 レジスタで
// 渡すため引数レジスタがずれないが、C では引数をずらさないための置き
// 換えとして、この統一シグネチャを使う。
//
// 式の生成は「文を出しながら一時変数 _tN へ値を残す」方式。一時変数は
// 関数スコープで宣言し（ブロックに波括弧を付けない。アセンブリ版の
// フレームが平坦なのと同じ）、GCC がレジスタへ割り付ける。
#define _POSIX_C_SOURCE 200809L
#include "spell.h"

// ---- 文字列バッファ（ラベル組み立て用） ----

typedef struct StrBuf StrBuf;
struct StrBuf {
    char* data;
    int len;
    int cap;
};

static void sb_init(StrBuf* sb) {
    sb->cap = 256;
    sb->len = 0;
    sb->data = malloc(sb->cap);
    sb->data[0] = '\0';
}

static void sb_putn(StrBuf* sb, const char* s, int n) {
    if (sb->len + n + 1 > sb->cap) {
        while (sb->len + n + 1 > sb->cap) {
            sb->cap *= 2;
        }
        sb->data = realloc(sb->data, sb->cap);
    }
    memcpy(sb->data + sb->len, s, (size_t)n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_put(StrBuf* sb, const char* s) {
    sb_putn(sb, s, (int)strlen(s));
}

static void sb_putc(StrBuf* sb, char c) {
    sb_putn(sb, &c, 1);
}

static void sb_printf(StrBuf* sb, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        return;
    }
    char* tmp = malloc((size_t)n + 1);
    vsnprintf(tmp, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    sb_putn(sb, tmp, n);
    free(tmp);
}

// ---- 名前の C 識別子化 ----
//
// アセンブリ版のラベルは `$`（ジェネリクス・署名の区切り）と `.`
// （メソッドの区切り）を含み、そのままでは C の識別子にできない。
// ここでは C 安全な形を直接組み立てる: 区切りの `$` は `_s`、
// `.` は `_d` とし、識別子中の `_` は `_u` へ逃がすことで単射にする
// （例: 関数 `a` のオーバーロード接尾辞 `_s1_sint` と、利用者が
// 書いた関数名 `a_s1_sint` の逃がし形 `a_us1_usint` は衝突しない）。

static Function* cg_functions;

static void sb_put_name_escaped(StrBuf* sb, const char* name, int len) {
    for (int i = 0; i < len; i++) {
        if (name[i] == '_') {
            sb_put(sb, "_u");
        } else {
            sb_putc(sb, name[i]);
        }
    }
}

// 型ラベル（アセンブリ版 print_type_label の C 安全形）
static void sb_c_type_label(StrBuf* sb, Type* t);

// クラス実体化のラベル（アセンブリ版 print_klass_label の C 安全形）
static void sb_c_klass_label_of(StrBuf* sb, Class* klass) {
    sb_put_name_escaped(sb, klass->name, klass->len);
    if (klass->origin) {
        for (int i = 0; i < klass->targ_count; i++) {
            sb_put(sb, "_s");
            sb_c_type_label(sb, klass->targs[i]);
        }
    }
}

static void sb_c_type_label(StrBuf* sb, Type* t) {
    switch (t->kind) {
        case TY_INT:
            sb_put(sb, "int");
            break;
        case TY_ARRAY:
            sb_put(sb, "array_s");
            sb_c_type_label(sb, t->elem);
            break;
        case TY_CLASS:
            sb_put_name_escaped(sb, t->klass->name, t->klass->len);
            for (int i = 0; i < t->targ_count; i++) {
                sb_put(sb, "_s");
                sb_c_type_label(sb, t->targs[i]);
            }
            break;
        default:
            sb_put(sb, "unknown");
            break;
    }
}

// 署名ラベル（アセンブリ版 print_sig_type_label の C 安全形）
static void sb_c_sig_type_label(StrBuf* sb, Type* t) {
    if (!t) {
        sb_put(sb, "unknown");
        return;
    }
    switch (t->kind) {
        case TY_VAR:
            sb_put(sb, "var_s");
            sb_put_name_escaped(sb, t->name, t->len);
            break;
        case TY_FUNC:
            sb_printf(sb, "fn_s%d", t->func_nparams);
            for (int i = 0; i < t->func_nparams; i++) {
                sb_put(sb, "_s");
                sb_c_sig_type_label(sb, t->func_params[i]);
            }
            sb_put(sb, "_s");
            sb_c_sig_type_label(sb, t->func_ret);
            break;
        default:
            sb_c_type_label(sb, t);
            break;
    }
}

// 同じ所属・同じ名前の定義が他にもあるか（codegen.c の fn_overloaded と同じ）
static bool fn_overloaded(Function* fn) {
    for (Function* o = cg_functions; o; o = o->next) {
        if (o != fn && o->klass == fn->klass && o->len == fn->len && !memcmp(o->name, fn->name, fn->len)) {
            return true;
        }
    }
    return false;
}

// オーバーロードの接尾辞（アセンブリ版 print_sig_suffix の C 安全形）
static void sb_c_sig_suffix(StrBuf* sb, Function* fn) {
    int off = fn->klass ? 1 : 0;
    sb_printf(sb, "_s%d", fn->nparams - off);
    for (int i = off; i < fn->nparams; i++) {
        sb_put(sb, "_s");
        sb_c_sig_type_label(sb, fn->param_types[i]);
    }
}

static bool fn_is_entry_main(Function* fn) {
    return !fn->klass && fn->nparams == 0 && fn->len == 4 && !memcmp(fn->name, "main", 4);
}

static bool fn_is_entry_init(Function* fn) {
    return !fn->klass && fn->nparams == 0 && fn->len == 12 && !memcmp(fn->name, "__spell_init", 12);
}

// 関数の C 名を malloc した文字列で返す。入口の2つは C の main から
// 呼ぶために固定名へ寄せる（spell の main はプロセスの入口ではない。
// プロセスの入口はこのバックエンドが最後に出す C の main が担い、
// argc / argv の退避もそこで行う。アセンブリ版で main が担っていた
// 役割の移し替えである）
static char* func_cname(Function* fn) {
    if (fn_is_entry_main(fn)) {
        return strdup("spell_entry_main");
    }
    if (fn_is_entry_init(fn)) {
        return strdup("spell_entry_init");
    }
    StrBuf sb;
    sb_init(&sb);
    if (fn->klass) {
        sb_c_klass_label_of(&sb, fn->klass);
        sb_put(&sb, "_d");
        sb_put_name_escaped(&sb, fn->name, fn->len);
        if (fn_overloaded(fn)) {
            sb_c_sig_suffix(&sb, fn);
        }
    } else {
        sb_put(&sb, "spell_f_");
        sb_put_name_escaped(&sb, fn->name, fn->len);
        if (fn_overloaded(fn)) {
            sb_c_sig_suffix(&sb, fn);
        }
    }
    return sb.data;
}

// グローバル変数の C 名（アセンブリ版の spell_g_ 接頭辞と同じ方針）
static char* global_cname(char* name, int len) {
    StrBuf sb;
    sb_init(&sb);
    sb_put(&sb, "spell_g_");
    sb_put_name_escaped(&sb, name, len);
    return sb.data;
}

// ---- 外部関数（型検査の署名表にある8つ） ----

typedef struct ExtInfo ExtInfo;
struct ExtInfo {
    const char* name;
    int arity;
};

static const ExtInfo ext_table[] = {
    { "getchar", 0 },
    { "putchar", 1 },
    { "fflush", 1 },
    { "ret3", 0 },
    { "add", 2 },
    { "sub", 2 },
    { "add6", 6 },
    { "sub6", 6 },
};

static const ExtInfo* find_ext(const char* name, int len) {
    for (int i = 0; i < 8; i++) {
        if ((int)strlen(ext_table[i].name) == len && !memcmp(ext_table[i].name, name, (size_t)len)) {
            return &ext_table[i];
        }
    }
    return NULL;
}

// 外部関数を関数値として使う場合のラッパ（後述）。環境引数を受ける
// 統一シグネチャに揃え、環境は捨てて実関数へ中継する。アセンブリ版は
// 環境を r10 で渡すため素の関数ポインタのままで済んだが、C では
// 引数位置がずれるため、この薄いラッパが要る
typedef struct WrapSpec WrapSpec;
struct WrapSpec {
    const ExtInfo* ext;
    WrapSpec* next;
};
static WrapSpec* wrap_specs = NULL;

static void add_wrap_spec(const ExtInfo* ext) {
    for (WrapSpec* w = wrap_specs; w; w = w->next) {
        if (w->ext == ext) {
            return;
        }
    }
    WrapSpec* w = calloc(1, sizeof(WrapSpec));
    w->ext = ext;
    w->next = wrap_specs;
    wrap_specs = w;
}

// ---- 到達可能性（step 63。codegen.c の walk_reachable / mark_function /
// mark_reachable と同じ走査に、C バックエンド固有の使用ビット
// （append ヘルパと外部関数のラッパ）を足したもの） ----

static int cg_used_builtins;
static int cg_used_copy_array;
static int cg_used_free_array;
static int cg_used_append;

static Function* find_plain_function(char* name, int len) {
    for (Function* fn = cg_functions; fn; fn = fn->next) {
        if (!fn->klass && fn->len == len && !memcmp(fn->name, name, len)) {
            return fn;
        }
    }
    return NULL;
}

static void mark_function(Function* fn);

static void walk_reachable(Node* node) {
    for (Node* n = node; n; n = n->next) {
        if (n->kind == ND_NEWARRAY && n->left_child && n->left_child->type
                && n->left_child->type->kind == TY_ARRAY) {
            cg_used_copy_array = 1;
        }
        if (n->kind == ND_COPY) {
            cg_used_copy_array = 1;
        }
        if (n->kind == ND_ASSIGN && n->drop_old) {
            cg_used_free_array = 1;
        }
        if (n->scope_drops) {
            cg_used_free_array = 1;
        }
        if (n->kind == ND_APPEND) {
            cg_used_append = 1;
            if (n->append_free_old) {
                cg_used_free_array = 1;
            }
        }
        if (n->kind == ND_FUNCALL) {
            if (n->builtin) {
                cg_used_builtins |= 1 << n->builtin;
            } else if (n->func) {
                mark_function(n->func);
            } else if (!n->klass) {
                mark_function(find_plain_function(n->name, n->len));
            }
        } else if (n->kind == ND_MCALL) {
            mark_function(n->func);
        } else if (n->kind == ND_MINMAX) {
            mark_function(n->func);
        } else if (n->kind == ND_MEMBER) {
            if (n->func) {
                mark_function(n->func);
            }
        } else if (n->kind == ND_FUNCREF) {
            if (n->func) {
                mark_function(n->func);
            } else if (find_plain_function(n->name, n->len)) {
                mark_function(find_plain_function(n->name, n->len));
            } else {
                const ExtInfo* ext = find_ext(n->name, n->len);
                if (ext) {
                    add_wrap_spec(ext);
                }
            }
        } else if (n->kind == ND_LAMBDA) {
            for (Capture* c = n->captures; c; c = c->next) {
                if (c->type && c->type->kind == TY_ARRAY) {
                    cg_used_copy_array = 1;
                }
            }
            if (n->func) {
                mark_function(n->func);
            } else {
                for (Function* f = cg_functions; f; f = f->next) {
                    if (f->is_lambda && f->len == n->len && !memcmp(f->name, n->name, n->len)) {
                        mark_function(f);
                        break;
                    }
                }
            }
        }
        walk_reachable(n->left_child);
        walk_reachable(n->right_child);
        walk_reachable(n->cond);
        walk_reachable(n->then);
        walk_reachable(n->els);
        walk_reachable(n->init);
        walk_reachable(n->inc);
        walk_reachable(n->body);
        walk_reachable(n->args);
        walk_reachable(n->drop_frees);
    }
}

static void mark_function(Function* fn) {
    if (!fn || fn->reachable) {
        return;
    }
    fn->reachable = true;
    if (fn->drop_vars) {
        cg_used_free_array = 1;
    }
    walk_reachable(fn->body);
}

static void mark_reachable(Function* prog) {
    cg_functions = prog;
    cg_used_builtins = 0;
    cg_used_copy_array = 0;
    cg_used_free_array = 0;
    cg_used_append = 0;
    wrap_specs = NULL;
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn->klass) {
            continue;
        }
        if ((fn->len == 4 && !memcmp(fn->name, "main", 4))
                || (fn->len == 12 && !memcmp(fn->name, "__spell_init", 12))) {
            mark_function(fn);
        }
    }
}

// ---- 出力 ----

static int out_indent = 0;

static void out(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    for (int i = 0; i < out_indent; i++) {
        printf("    ");
    }
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

// ---- 生成中の状態 ----

static Function* cg_current_fn = NULL;
// 生成中の関数がラムダの場合、その環境ポインタ退避スロットのオフセット
static int current_env_offset = 0;
// 一時変数の番号（関数ごとに振り直す）
static int tmp_counter = 0;
static int ptr_counter = 0;
static int itr_counter = 0;

// 新しい一時変数を宣言して番号を返す
static int new_tmp(void) {
    int t = tmp_counter++;
    out("int64_t _t%d = 0;", t);
    return t;
}

// 数値リテラルの C 表記
static void sb_num(StrBuf* sb, long val) {
    if (val == INT64_MIN) {
        sb_put(sb, "INT64_MIN");
        return;
    }
    sb_printf(sb, "%ldLL", val);
}

// __rt_spell_copy_array の深さ引数: 配列の入れ子段数 - 1
// （codegen.c の copy_depth と同じ）
static int copy_depth(Type* t) {
    int depth = 0;
    for (; t && t->kind == TY_ARRAY; t = t->elem) {
        depth++;
    }
    return depth > 0 ? depth - 1 : 0;
}

// ---- ブロックスコープの解放（step 102。codegen.c と同じ積み重ね） ----

typedef struct CgScope CgScope;
struct CgScope {
    DropVar* drops;
    CgScope* next;
};
static CgScope* cg_scopes = NULL;
static int cg_scope_depth = 0;
static int loop_scope_depth = 0;

static void cg_scope_push(DropVar* drops) {
    if (!drops) {
        return;
    }
    CgScope* s = calloc(1, sizeof(CgScope));
    s->drops = drops;
    s->next = cg_scopes;
    cg_scopes = s;
    cg_scope_depth++;
}

// 1変数の解放: スロットの値を解放し、スロットを 0 にする
static void emit_drop_var(DropVar* dv) {
    // step 125: C バックエンドはインスタンス解放に未対応のため、
    // クラス型のエントリは従来どおり漏れる側に倒す（配列として
    // 解放するとヒープを壊す）
    if (dv->type && dv->type->kind == TY_CLASS) {
        return;
    }
    out("__rt_spell_free_array(_f[%d], %d);", layout_frame_slot_index(dv->offset) - 1, copy_depth(dv->type));
    out("_f[%d] = 0;", layout_frame_slot_index(dv->offset) - 1);
}

// 深さ depth より上にあるスコープを内側から順に解放する（積み重ねは変えない）
static void emit_scopes_above(int depth) {
    int d = cg_scope_depth;
    for (CgScope* s = cg_scopes; s && d > depth; s = s->next, d--) {
        for (DropVar* dv = s->drops; dv; dv = dv->next) {
            emit_drop_var(dv);
        }
    }
}

// 最も内側のスコープを取り除き、その変数を解放する
static void cg_scope_pop_emit(void) {
    if (!cg_scopes) {
        return;
    }
    CgScope* s = cg_scopes;
    cg_scopes = s->next;
    cg_scope_depth--;
    for (DropVar* dv = s->drops; dv; dv = dv->next) {
        emit_drop_var(dv);
    }
}

// ムーブ元の変数を 0 にする（codegen.c の emit_zero_move_src と同じ）
static void emit_zero_move_src(Node* src) {
    if (src->kind == ND_LVAR) {
        out("_f[%d] = 0;", layout_frame_slot_index(src->offset) - 1);
    } else if (src->kind == ND_GVAR) {
        char* g = global_cname(src->name, src->len);
        out("%s = 0;", g);
    }
}

// ---- 前方宣言 ----

static int emit_expr(Node* node);
static int emit_discard(Node* node);
static int emit_addr(Node* node);

// 引数列を左から右へ評価し、一時変数の番号列を返す
static int* emit_args(Node* args, int* out_count) {
    int n = 0;
    for (Node* a = args; a; a = a->next) {
        n++;
    }
    int* ids = malloc(sizeof(int) * (size_t)(n ? n : 1));
    int i = 0;
    for (Node* a = args; a; a = a->next) {
        ids[i++] = emit_expr(a);
    }
    *out_count = n;
    return ids;
}

// 外部関数の呼び出し式を sb へ書く。arg_names は引数の式文字列の列。
// 戻り値の扱いはアセンブリ版に合わせる: getchar / putchar は符号拡張
// （アセンブリ版が movsxd する）、fflush と tests/funcs.c のヘルパは
// 32 ビットの戻り値がレジスタ上位へゼロ拡張されたまま使われるため
// uint32_t 経由で揃える
static void sb_extern_call(StrBuf* sb, const ExtInfo* ext, char** arg_names) {
    const char* name = ext->name;
    if (!strcmp(name, "getchar")) {
        sb_put(sb, "(int64_t)getchar()");
    } else if (!strcmp(name, "putchar")) {
        sb_printf(sb, "(int64_t)putchar((int)%s)", arg_names[0]);
    } else if (!strcmp(name, "fflush")) {
        sb_printf(sb, "(int64_t)(uint32_t)fflush((FILE*)(intptr_t)%s)", arg_names[0]);
    } else if (!strcmp(name, "ret3")) {
        sb_put(sb, "(int64_t)(uint32_t)ret3()");
    } else {
        // add / sub / add6 / sub6（tests/funcs.c、int の引数と戻り値）
        sb_printf(sb, "(int64_t)(uint32_t)%s(", name);
        for (int i = 0; i < ext->arity; i++) {
            if (i) {
                sb_put(sb, ", ");
            }
            sb_printf(sb, "(int)%s", arg_names[i]);
        }
        sb_put(sb, ")");
    }
}

// __init__ の本体が「self.<フィールド> = 引数かリテラル」という代入文
// だけからなるか（codegen.c の init_is_trivial と同じ判定）
static bool init_is_trivial(Function* init, int nargs) {
    if (!init) {
        return false;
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

// ---- 左辺値のアドレス ----
// アドレス（バイトアドレス）を int64_t として持つ一時変数の番号を返す
static int emit_addr(Node* node) {
    int t = new_tmp();
    switch (node->kind) {
        case ND_GVAR: {
            char* g = global_cname(node->name, node->len);
            out("_t%d = (int64_t)(intptr_t)&%s;", t, g);
            return t;
        }
        case ND_LVAR:
            out("_t%d = (int64_t)(intptr_t)&_f[%d];", t, layout_frame_slot_index(node->offset) - 1);
            return t;
        case ND_CAPVAR:
            out("_t%d = (int64_t)(intptr_t)&((int64_t*)(intptr_t)_f[%d])[%d];",
                t, layout_frame_slot_index(current_env_offset) - 1, layout_frame_slot_index(node->offset));
            return t;
        case ND_UNARY:
            if (node->op.unop == OP_DEREF) {
                // デリファレンスの左辺値は、ポインタそのもの
                int inner = emit_expr(node->left_child);
                out("_t%d = _t%d;", t, inner);
                return t;
            }
            break;
        case ND_INDEX: {
            int base = emit_expr(node->left_child);
            int idx = emit_expr(node->right_child);
            if (node->left_child->type && node->left_child->type->kind == TY_ARRAY) {
                // 添え字の回り込み（step 86）。生成ファイル内の
                // __spell_idxw がアセンブリ版と同じ条件分岐で正規化する
                out("_t%d = __spell_idxw(_t%d, _t%d);", t, base, idx);
            } else {
                out("_t%d = (int64_t)((uint64_t)_t%d + (uint64_t)_t%d * %dULL);", t, base, idx, layout_word_bytes());
            }
            return t;
        }
        case ND_MEMBER: {
            int obj = emit_expr(node->left_child);
            out("_t%d = _t%d + %d;", t, obj, node->offset);
            return t;
        }
        default:
            break;
    }
    error_internal("代入の処理で想定外の形式を検出しました");
    return t;
}

// ---- 式と文の生成 ----

// 分岐の本体（ブロックでない単文でスコープ解放を持つ場合）の値を dst へ
// （codegen.c の gen_rax_branch と同じ）
static void emit_branch_value(Node* child, int dst) {
    if (!child->scope_drops || child->kind == ND_BLOCK) {
        int t = emit_expr(child);
        out("_t%d = _t%d;", dst, t);
        return;
    }
    cg_scope_push(child->scope_drops);
    int t = emit_expr(child);
    out("_t%d = _t%d;", dst, t);
    cg_scope_pop_emit();
}

// 呼び出しの ", _tX, _tY ..." 部分を sb へ足す
static void sb_temp_args(StrBuf* sb, int* ids, int n) {
    for (int i = 0; i < n; i++) {
        sb_printf(sb, ", _t%d", ids[i]);
    }
}

static int emit_expr(Node* node) {
    int dst = new_tmp();
    switch (node->kind) {
        case ND_NUM: {
            StrBuf sb;
            sb_init(&sb);
            sb_num(&sb, node->val);
            out("_t%d = %s;", dst, sb.data);
            break;
        }
        case ND_BOOL:
            out("_t%d = %ldLL;", dst, node->val);
            break;
        case ND_LVAR:
            out("_t%d = _f[%d];", dst, layout_frame_slot_index(node->offset) - 1);
            if (node->move_read) {
                // last-use ムーブ（step 102）: 読んだ直後にスロットを 0 にする
                emit_zero_move_src(node);
            }
            break;
        case ND_GVAR: {
            char* g = global_cname(node->name, node->len);
            out("_t%d = %s;", dst, g);
            if (node->move_read) {
                emit_zero_move_src(node);
            }
            break;
        }
        case ND_CAPVAR:
            out("_t%d = ((int64_t*)(intptr_t)_f[%d])[%d];",
                dst, layout_frame_slot_index(current_env_offset) - 1, layout_frame_slot_index(node->offset));
            break;
        case ND_UNARY: {
            if (node->op.unop == OP_ADDR) {
                int a = emit_addr(node->left_child);
                out("_t%d = _t%d;", dst, a);
            } else if (node->op.unop == OP_DEREF) {
                int p = emit_expr(node->left_child);
                out("_t%d = *(int64_t*)(intptr_t)_t%d;", dst, p);
            } else if (node->op.unop == OP_NOT) {
                int v = emit_expr(node->left_child);
                out("_t%d = (_t%d == 0);", dst, v);
            } else if (node->op.unop == OP_BITNOT) {
                int v = emit_expr(node->left_child);
                out("_t%d = ~_t%d;", dst, v);
            } else {
                error_internal("単項演算の処理で想定外の演算子を検出しました");
            }
            break;
        }
        case ND_INDEX: {
            int a = emit_addr(node);
            out("_t%d = *(int64_t*)(intptr_t)_t%d;", dst, a);
            break;
        }
        case ND_LEN: {
            int v = emit_expr(node->left_child);
            out("_t%d = ((int64_t*)(intptr_t)_t%d)[-1];", dst, v);
            break;
        }
        case ND_RANGESUM: {
            if (node->val >= 3) {
                // 番兵化形はキャッシュのない C 版では素通し
                int v = node->val == 4 ? emit_addr(node->left_child)
                    : emit_expr(node->left_child);
                out("_t%d = _t%d;", dst, v);
                break;
            }
            // step 164: 凍結中の C バックエンドは配列ヘッダを
            // 従来形のままにし、区間和はキャッシュなしで直接
            // 計算する（正規化の規約はアセンブリ版と同じ）
            int arr = emit_expr(node->left_child);
            int lo = new_tmp();
            int hi = new_tmp();
            int incl = new_tmp();
            if (node->val == 2) {
                int r = emit_expr(node->args);
                out("_t%d = ((int64_t*)(intptr_t)_t%d)[0];", lo, r);
                out("_t%d = ((int64_t*)(intptr_t)_t%d)[1];", hi, r);
                out("_t%d = ((int64_t*)(intptr_t)_t%d)[2];", incl, r);
            } else {
                int l = emit_expr(node->args);
                int h = emit_expr(node->right_child);
                out("_t%d = _t%d;", lo, l);
                out("_t%d = _t%d;", hi, h);
                out("_t%d = %ld;", incl, node->val);
            }
            int len = new_tmp();
            out("_t%d = ((int64_t*)(intptr_t)_t%d)[-1];", len, arr);
            out("if (_t%d < 0) _t%d += _t%d;", lo, lo, len);
            out("if (_t%d < 0) _t%d = 0;", lo, lo);
            out("if (_t%d > _t%d) _t%d = _t%d;", lo, len, lo, len);
            out("if (_t%d != 0) { if (_t%d < 0) _t%d += _t%d; if (_t%d < -1) _t%d = -1; if (_t%d > _t%d - 1) _t%d = _t%d - 1; _t%d += 1; }",
                incl, hi, hi, len, hi, hi, hi, len, hi, len, hi);
            out("else { if (_t%d < 0) _t%d += _t%d; if (_t%d < 0) _t%d = 0; if (_t%d > _t%d) _t%d = _t%d; }",
                hi, hi, len, hi, hi, hi, len, hi, len);
            out("_t%d = 0;", dst);
            int li = itr_counter++;
            out("for (int64_t _i%d = _t%d; _i%d < _t%d; _i%d++) _t%d = (int64_t)((uint64_t)_t%d + (uint64_t)((int64_t*)(intptr_t)_t%d)[_i%d]);",
                li, lo, li, hi, li, dst, dst, arr, li);
            break;
        }
        case ND_BINOP: {
            if (node->op.binop == OP_AND) {
                int l = emit_expr(node->left_child);
                out("if (_t%d != 0) {", l);
                out_indent++;
                int r = emit_expr(node->right_child);
                out("_t%d = (_t%d != 0);", dst, r);
                out_indent--;
                out("}");
                break;
            }
            if (node->op.binop == OP_OR) {
                int l = emit_expr(node->left_child);
                out("_t%d = 1;", dst);
                out("if (_t%d == 0) {", l);
                out_indent++;
                int r = emit_expr(node->right_child);
                out("_t%d = (_t%d != 0);", dst, r);
                out_indent--;
                out("}");
                break;
            }
            int l = emit_expr(node->left_child);
            int r = emit_expr(node->right_child);
            switch (node->op.binop) {
                case OP_ADD:
                    out("_t%d = (int64_t)((uint64_t)_t%d + (uint64_t)_t%d);", dst, l, r);
                    break;
                case OP_SUB:
                    out("_t%d = (int64_t)((uint64_t)_t%d - (uint64_t)_t%d);", dst, l, r);
                    break;
                case OP_MUL:
                    out("_t%d = (int64_t)((uint64_t)_t%d * (uint64_t)_t%d);", dst, l, r);
                    break;
                case OP_DIV:
                    out("_t%d = __spell_div(_t%d, _t%d);", dst, l, r);
                    break;
                case OP_MOD:
                    out("_t%d = __spell_mod(_t%d, _t%d);", dst, l, r);
                    break;
                case OP_BITAND:
                    out("_t%d = _t%d & _t%d;", dst, l, r);
                    break;
                case OP_BITOR:
                    out("_t%d = _t%d | _t%d;", dst, l, r);
                    break;
                case OP_BITXOR:
                    out("_t%d = _t%d ^ _t%d;", dst, l, r);
                    break;
                case OP_SHL:
                    out("_t%d = __spell_shl(_t%d, _t%d);", dst, l, r);
                    break;
                case OP_SHR:
                    out("_t%d = __spell_shr(_t%d, _t%d);", dst, l, r);
                    break;
                case OP_EQ:
                    out("_t%d = (_t%d == _t%d);", dst, l, r);
                    break;
                case OP_NE:
                    out("_t%d = (_t%d != _t%d);", dst, l, r);
                    break;
                case OP_LT:
                    out("_t%d = (_t%d < _t%d);", dst, l, r);
                    break;
                case OP_LE:
                    out("_t%d = (_t%d <= _t%d);", dst, l, r);
                    break;
                default:
                    error_internal("二項演算の処理で想定外の演算子を検出しました");
                    break;
            }
            break;
        }
        case ND_COPY: {
            int v = emit_expr(node->left_child);
            out("_t%d = __rt_spell_copy_array(_t%d, %d);", dst, v, copy_depth(node->type));
            break;
        }
        case ND_MINMAX: {
            // スカラーの min / max（step 100）。アセンブリ版は一時
            // スロット上で cmov で畳み込むが、C では条件代入で同じ
            int n = 0;
            int* ids = emit_args(node->args, &n);
            // 現在値は最初の引数の一時変数に置き、候補が勝てばその場で
            // 書き換える（アセンブリ版の一時スロット + cmov と同じ）
            int cur = ids[0];
            for (int i = 1; i < n; i++) {
                if (node->func) {
                    // クラス経路: min は __lt__(候補, 現在値)、max は
                    // __lt__(現在値, 候補) が真なら候補へ切り替える
                    char* fname = func_cname(node->func);
                    int cond = new_tmp();
                    if (node->val) {
                        out("_t%d = %s(0, _t%d, _t%d);", cond, fname, ids[i], cur);
                    } else {
                        out("_t%d = %s(0, _t%d, _t%d);", cond, fname, cur, ids[i]);
                    }
                    out("if (_t%d) _t%d = _t%d;", cond, cur, ids[i]);
                } else {
                    out("if (_t%d %s _t%d) _t%d = _t%d;",
                        ids[i], node->val ? "<" : ">", cur, cur, ids[i]);
                }
            }
            out("_t%d = _t%d;", dst, cur);
            break;
        }
        case ND_ASSIGN: {
            Node* left = node->left_child;
            if (left->kind == ND_LVAR) {
                // 単純なローカル代入（codegen.c の gen_rax_assign と同じ順序）
                int v = emit_expr(node->right_child);
                if (node->drop_old) {
                    out("__rt_spell_free_array(_f[%d], %d);", layout_frame_slot_index(left->offset) - 1, node->drop_depth);
                }
                out("_f[%d] = _t%d;", layout_frame_slot_index(left->offset) - 1, v);
                if (node->multi_move) {
                    emit_zero_move_src(node->right_child);
                }
                out("_t%d = _t%d;", dst, v);
                break;
            }
            if (left->kind == ND_GVAR) {
                int v = emit_expr(node->right_child);
                char* g = global_cname(left->name, left->len);
                if (node->drop_old) {
                    out("__rt_spell_free_array(%s, %d);", g, node->drop_depth);
                }
                out("%s = _t%d;", g, v);
                if (node->multi_move) {
                    emit_zero_move_src(node->right_child);
                }
                out("_t%d = _t%d;", dst, v);
                break;
            }
            // 一般の左辺: アドレスを先に計算し、値を評価してから格納する
            // （凍結中のため旧順序のまま。codegen.c の gen_assign は
            // 添え字格納の右辺干渉の修正で右辺先行に変更済み）
            int a = emit_addr(left);
            int v = emit_expr(node->right_child);
            if (node->drop_old) {
                out("__rt_spell_free_array(*(int64_t*)(intptr_t)_t%d, %d);", a, node->drop_depth);
            }
            out("*(int64_t*)(intptr_t)_t%d = _t%d;", a, v);
            if (node->multi_move) {
                emit_zero_move_src(node->right_child);
            }
            out("_t%d = _t%d;", dst, v);
            break;
        }
        case ND_ARRAY: {
            int n = node->array_len;
            int* ids = malloc(sizeof(int) * (size_t)(n ? n : 1));
            int i = 0;
            for (Node* e = node->body; e; e = e->next) {
                ids[i++] = emit_expr(e);
            }
            int p = ptr_counter++;
            out("int64_t* _p%d = (int64_t*)malloc(%d);", p, layout_word_bytes() * (n + 2));
            out("_p%d[0] = %d;", p, n);
            out("_p%d[1] = %d;", p, n);
            for (i = 0; i < n; i++) {
                out("_p%d[%d] = _t%d;", p, 2 + i, ids[i]);
            }
            out("_t%d = (int64_t)(intptr_t)(_p%d + 2);", dst, p);
            break;
        }
        case ND_NEWARRAY: {
            int fill = emit_expr(node->left_child);
            int cnt = emit_expr(node->right_child);
            // 負の長さは空配列として扱う（codegen.c と同じ。step 82）
            out("if (_t%d < 0) _t%d = 0;", cnt, cnt);
            int p = ptr_counter++;
            out("int64_t* _p%d = (int64_t*)malloc(((uint64_t)_t%d + 2ULL) * %dULL);", p, cnt, layout_word_bytes());
            out("_p%d[0] = _t%d;", p, cnt);
            out("_p%d[1] = _t%d;", p, cnt);
            int li = itr_counter++;
            if (node->left_child->type && node->left_child->type->kind == TY_ARRAY) {
                // fill が配列なら各スロットへ構造複製を入れる（step 82/96）
                int depth = 0;
                for (Type* t = node->left_child->type; t && t->kind == TY_ARRAY; t = t->elem) {
                    depth++;
                }
                if (depth > 0) {
                    depth--;
                }
                out("for (int64_t _i%d = 0; _i%d < _t%d; _i%d++) _p%d[2 + _i%d] = __rt_spell_copy_array(_t%d, %d);",
                    li, li, cnt, li, p, li, fill, depth);
            } else {
                out("for (int64_t _i%d = 0; _i%d < _t%d; _i%d++) _p%d[2 + _i%d] = _t%d;",
                    li, li, cnt, li, p, li, fill);
            }
            out("_t%d = (int64_t)(intptr_t)(_p%d + 2);", dst, p);
            break;
        }
        case ND_APPEND: {
            // 評価順はアセンブリ版と同じ: 対象スロットのアドレス →
            // 値 → スロット読み直し（生成ファイル内の __spell_append）
            int a = emit_addr(node->left_child);
            int v = emit_expr(node->args);
            out("_t%d = __spell_append((int64_t*)(intptr_t)_t%d, _t%d, %d);",
                dst, a, v, node->append_free_old ? 1 : 0);
            break;
        }
        case ND_FUNCALL: {
            if (node->klass) {
                // 構築: calloc の後に __init__ を呼ぶ（単純な __init__ は
                // codegen.c と同じく埋め込む）
                int n = 0;
                int* ids = emit_args(node->args, &n);
                if (n > 5) {
                    error_plain("`__init__`に渡せる引数は5個までですが、%d個が指定されています", n);
                }
                int size = 0;
                for (Field* f = node->klass->fields; f; f = f->next) {
                    size += layout_field_bytes(f->type);
                }
                if (size == 0) {
                    size = layout_word_bytes();
                }
                out("_t%d = (int64_t)(intptr_t)calloc(1, %d);", dst, size);
                bool inlined = init_is_trivial(node->func, n);
                if (inlined) {
                    for (Node* st = node->func->body; st; st = st->next) {
                        Node* rhs = st->right_child;
                        int foff = st->left_child->offset;
                        if (rhs->kind == ND_LVAR) {
                            out("((int64_t*)(intptr_t)_t%d)[%d] = _t%d;",
                                dst, layout_frame_slot_index(foff), ids[layout_frame_slot_index(rhs->offset) - 2]);
                        } else {
                            StrBuf sb;
                            sb_init(&sb);
                            sb_num(&sb, rhs->val);
                            out("((int64_t*)(intptr_t)_t%d)[%d] = %s;", dst, layout_frame_slot_index(foff), sb.data);
                        }
                    }
                } else if (node->func) {
                    char* fname = func_cname(node->func);
                    StrBuf sb;
                    sb_init(&sb);
                    sb_printf(&sb, "%s(0, _t%d", fname, dst);
                    sb_temp_args(&sb, ids, n);
                    sb_put(&sb, ");");
                    out("%s", sb.data);
                }
                break;
            }
            if (node->builtin) {
                static const char* rt_names[] = {
                    NULL,
                    "__rt_spell_argc",
                    "__rt_spell_argv_chars",
                    "__rt_spell_read_file_chars",
                    "__rt_spell_io_ok",
                    "__rt_spell_write_file_chars",
                    "__rt_spell_stderr_chars",
                    "__rt_spell_exit",
                    "__rt_spell_read_stdin_chars",
                    "__rt_spell_int_to_str",
                    "__rt_spell_print_int",
                    [BUILTIN_CHAR_ARRAY_EQ] = "__rt_spell_word_array_eq",
                    [BUILTIN_INT_ARRAY_EQ] = "__rt_spell_word_array_eq",
                };
                int n = 0;
                int* ids = emit_args(node->args, &n);
                StrBuf sb;
                sb_init(&sb);
                sb_printf(&sb, "_t%d = %s(", dst, rt_names[node->builtin]);
                for (int i = 0; i < n; i++) {
                    if (i) {
                        sb_put(&sb, ", ");
                    }
                    sb_printf(&sb, "_t%d", ids[i]);
                }
                sb_put(&sb, ");");
                out("%s", sb.data);
                break;
            }
            int n = 0;
            int* ids = emit_args(node->args, &n);
            if (n > 6) {
                error_plain("関数に渡せる引数は6個までですが、%d個が指定されています", n);
            }
            Function* target = node->func;
            if (!target) {
                target = find_plain_function(node->name, node->len);
            }
            if (target) {
                char* fname = func_cname(target);
                StrBuf sb;
                sb_init(&sb);
                sb_printf(&sb, "_t%d = %s(0", dst, fname);
                sb_temp_args(&sb, ids, n);
                sb_put(&sb, ");");
                out("%s", sb.data);
            } else {
                // 外部関数（libc と tests/funcs.c の8つだけがここへ来る）
                const ExtInfo* ext = find_ext(node->name, node->len);
                if (!ext) {
                    error_internal("未解決の関数呼び出しが残っています");
                }
                char** arg_names = malloc(sizeof(char*) * (size_t)(n ? n : 1));
                for (int i = 0; i < n; i++) {
                    char* buf = malloc(32);
                    snprintf(buf, 32, "_t%d", ids[i]);
                    arg_names[i] = buf;
                }
                StrBuf sb;
                sb_init(&sb);
                sb_printf(&sb, "_t%d = ", dst);
                sb_extern_call(&sb, ext, arg_names);
                sb_put(&sb, ";");
                out("%s", sb.data);
                // getchar / putchar の符号拡張は sb_extern_call 側で
                // 式に含めている（アセンブリ版の movsxd に対応）
            }
            break;
        }
        case ND_MCALL: {
            int recv = emit_expr(node->left_child);
            int n = 0;
            int* ids = emit_args(node->args, &n);
            if (n > 5) {
                error_plain("メソッドに渡せる引数は5個までですが、%d個が指定されています", n);
            }
            if (!node->func) {
                error_internal("メソッドが解決されていません");
            }
            char* fname = func_cname(node->func);
            StrBuf sb;
            sb_init(&sb);
            sb_printf(&sb, "_t%d = %s(0, _t%d", dst, fname, recv);
            sb_temp_args(&sb, ids, n);
            sb_put(&sb, ");");
            out("%s", sb.data);
            break;
        }
        case ND_MEMBER: {
            int recv = emit_expr(node->left_child);
            if (node->func) {
                // プロパティ形式のメソッド呼び出し
                char* fname = func_cname(node->func);
                out("_t%d = %s(0, _t%d);", dst, fname, recv);
            } else {
                out("_t%d = ((int64_t*)(intptr_t)_t%d)[%d];", dst, recv, layout_frame_slot_index(node->offset));
            }
            break;
        }
        case ND_FUNCREF: {
            // 関数値の組（[0]=コード、[8]=環境ポインタ）をヒープに作る
            const char* target = NULL;
            char* fname = NULL;
            if (node->func) {
                fname = func_cname(node->func);
                target = fname;
            } else if (find_plain_function(node->name, node->len)) {
                fname = func_cname(find_plain_function(node->name, node->len));
                target = fname;
            } else {
                const ExtInfo* ext = find_ext(node->name, node->len);
                if (!ext) {
                    error_internal("関数参照が解決されていません");
                }
                StrBuf sb;
                sb_init(&sb);
                sb_printf(&sb, "__wrap_%s", ext->name);
                target = sb.data;
            }
            int p = ptr_counter++;
            out("int64_t* _p%d = (int64_t*)malloc(%d);", p, layout_closure_size(0));
            out("_p%d[0] = (int64_t)(uintptr_t)(void*)%s;", p, target);
            out("_p%d[1] = 0;", p);
            out("_t%d = (int64_t)(intptr_t)_p%d;", dst, p);
            break;
        }
        case ND_LAMBDA: {
            if (!node->func) {
                error_internal("ラムダの関数が解決されていません");
            }
            char* fname = func_cname(node->func);
            int ncaptures = 0;
            for (Capture* c = node->captures; c; c = c->next) {
                ncaptures++;
            }
            // 捕捉値は先に一時変数へ集める（アセンブリ版は組のポインタを
            // スタックへ退避しながら1つずつ詰めるが、捕捉元の読み取りは
            // コピー呼び出しで変化しないため、観測できる順序は同じ）
            int* cap_ids = malloc(sizeof(int) * (size_t)(ncaptures ? ncaptures : 1));
            int ci = 0;
            for (Capture* c = node->captures; c; c = c->next) {
                int v = new_tmp();
                if (c->src_is_env) {
                    out("_t%d = ((int64_t*)(intptr_t)_f[%d])[%d];",
                        v, layout_frame_slot_index(current_env_offset) - 1, layout_frame_slot_index(c->src_offset));
                } else {
                    out("_t%d = _f[%d];", v, layout_frame_slot_index(c->src_offset) - 1);
                }
                if (c->type && c->type->kind == TY_ARRAY) {
                    out("_t%d = __rt_spell_copy_array(_t%d, %d);", v, v, copy_depth(c->type));
                }
                cap_ids[ci++] = v;
            }
            int p = ptr_counter++;
            out("int64_t* _p%d = (int64_t*)malloc(%d);", p, layout_closure_size(ncaptures));
            out("_p%d[0] = (int64_t)(uintptr_t)(void*)%s;", p, fname);
            if (ncaptures == 0 && !node->func->local_def_self_offset) {
                out("_p%d[1] = 0;", p);
            } else {
                out("_p%d[1] = (int64_t)(intptr_t)(_p%d + 2);", p, p);
                ci = 0;
                for (Capture* c = node->captures; c; c = c->next) {
                    out("_p%d[%d] = _t%d;", p, 2 + layout_frame_slot_index(c->env_offset), cap_ids[ci++]);
                }
            }
            out("_t%d = (int64_t)(intptr_t)_p%d;", dst, p);
            break;
        }
        case ND_VCALL: {
            int pair = emit_expr(node->left_child);
            int n = 0;
            int* ids = emit_args(node->args, &n);
            if (n > 6) {
                error_plain("関数に渡せる引数は6個までですが、%d個が指定されています", n);
            }
            StrBuf sb;
            sb_init(&sb);
            sb_printf(&sb, "_t%d = ((int64_t (*)(int64_t", dst);
            for (int i = 0; i < n; i++) {
                sb_put(&sb, ", int64_t");
            }
            sb_printf(&sb, "))((void*)*(int64_t*)(intptr_t)_t%d))(((int64_t*)(intptr_t)_t%d)[1]", pair, pair);
            sb_temp_args(&sb, ids, n);
            sb_put(&sb, ");");
            out("%s", sb.data);
            break;
        }
        case ND_CONDITIONAL:
        case ND_IF: {
            int cond = emit_expr(node->cond);
            out("if (_t%d != 0) {", cond);
            out_indent++;
            emit_branch_value(node->then, dst);
            out_indent--;
            if (node->els) {
                out("} else {");
                out_indent++;
                emit_branch_value(node->els, dst);
                out_indent--;
            }
            out("}");
            break;
        }
        case ND_WHILE: {
            int saved_loop_depth = loop_scope_depth;
            loop_scope_depth = cg_scope_depth;
            out("while (1) {");
            out_indent++;
            int cond = emit_expr(node->cond);
            out("if (_t%d == 0) break;", cond);
            if (node->then && node->then->scope_drops && node->then->kind != ND_BLOCK) {
                cg_scope_push(node->then->scope_drops);
                emit_discard(node->then);
                cg_scope_pop_emit();
            } else if (node->then) {
                emit_discard(node->then);
            }
            out_indent--;
            out("}");
            loop_scope_depth = saved_loop_depth;
            // while 式の値は 0（dst は 0 で初期化されている）
            break;
        }
        case ND_BLOCK: {
            bool pushed = node->scope_drops != NULL;
            cg_scope_push(node->scope_drops);
            Node* tail = node->body;
            if (tail) {
                while (tail->next) {
                    emit_discard(tail);
                    tail = tail->next;
                }
                int t = emit_expr(tail);
                out("_t%d = _t%d;", dst, t);
            }
            for (Node* f = node->drop_frees; f; f = f->next) {
                emit_discard(f);
            }
            if (pushed) {
                cg_scope_pop_emit();
            }
            break;
        }
        case ND_RETURN: {
            int v = dst;
            if (node->left_child) {
                v = emit_expr(node->left_child);
            }
            if (node->ret_move_offset) {
                // 所有移転で返すローカルは、終了時ドロップで解放されない
                // ようスロットを空にしておく（step 101）
                out("_f[%d] = 0;", layout_frame_slot_index(node->ret_move_offset) - 1);
            }
            // 終了時ドロップとブロック終了ドロップ（戻り値は C の
            // 変数にあるため、解放をまたいでも壊れない）
            emit_scopes_above(0);
            if (cg_current_fn) {
                for (DropVar* dv = cg_current_fn->drop_vars; dv; dv = dv->next) {
                    if (dv->type && dv->type->kind == TY_CLASS) {
                        continue;
                    }
                    out("__rt_spell_free_array(_f[%d], %d);", layout_frame_slot_index(dv->offset) - 1, copy_depth(dv->type));
                }
            }
            out("return _t%d;", v);
            break;
        }
        case ND_BREAK:
            emit_scopes_above(loop_scope_depth);
            out("break;");
            break;
        case ND_CONTINUE:
            emit_scopes_above(loop_scope_depth);
            out("continue;");
            break;
        default:
            error_internal("コード生成で想定外の形式を検出しました");
            break;
    }
    return dst;
}

// 文として評価し、値を捨てる（評価自体は省略しない）。
// 戻り値はその文の値を持つ一時変数の番号（関数の末尾まで落ちた場合の
// 戻り値に使う。アセンブリ版で gen_discard の後に rax へ残る値と同じ）
static int emit_discard(Node* node) {
    if (node->kind == ND_BLOCK) {
        bool pushed = node->scope_drops != NULL;
        cg_scope_push(node->scope_drops);
        int last = new_tmp();
        for (Node* tail = node->body; tail; tail = tail->next) {
            last = emit_discard(tail);
        }
        for (Node* f = node->drop_frees; f; f = f->next) {
            emit_discard(f);
        }
        if (pushed) {
            cg_scope_pop_emit();
        }
        return last;
    }
    return emit_expr(node);
}

// ---- ランタイムヘルパ（生成ファイル内に出す C 実装） ----
//
// アセンブリ版がアセンブリで埋め込むヘルパの C 版。到達可能なコードが
// 使うものだけを出す（step 63 と同じ方針）。配列のレイアウトは
// コンパイラが作るものと同一（要素の16バイト手前に容量、8バイト手前に
// 長さ。生成時は cap = len）

static void emit_rt_prototypes(void) {
    if (cg_used_builtins & (1 << BUILTIN_PRINT_INT)) {
        printf("static int64_t __rt_spell_print_int(int64_t);\n");
    }
    if (cg_used_builtins & ((1 << BUILTIN_CHAR_ARRAY_EQ) | (1 << BUILTIN_INT_ARRAY_EQ))) {
        printf("static int64_t __rt_spell_word_array_eq(int64_t, int64_t);\n");
    }
    if (cg_used_builtins & (1 << BUILTIN_INT_TO_STR)) {
        printf("static int64_t __rt_spell_int_to_str(int64_t);\n");
    }
    if (cg_used_copy_array) {
        printf("static int64_t __rt_spell_copy_array(int64_t, int64_t);\n");
    }
    if (cg_used_free_array) {
        printf("static void __rt_spell_free_array(int64_t, int64_t);\n");
    }
    if (cg_used_append) {
        printf("static int64_t __spell_append(int64_t*, int64_t, int);\n");
    }
    if (cg_used_builtins & ((1 << BUILTIN_ARGV_CHARS) | (1 << BUILTIN_READ_FILE_CHARS))) {
        printf("static int64_t __spell_empty_array(void);\n");
    }
    if (cg_used_builtins & ((1 << BUILTIN_READ_FILE_CHARS) | (1 << BUILTIN_WRITE_FILE_CHARS) | (1 << BUILTIN_STDERR_CHARS))) {
        printf("static char* __rt_spell_chars_to_bytes(int64_t, int64_t*);\n");
    }
    if (cg_used_builtins & (1 << BUILTIN_ARGC)) {
        printf("static int64_t __rt_spell_argc(void);\n");
    }
    if (cg_used_builtins & (1 << BUILTIN_ARGV_CHARS)) {
        printf("static int64_t __rt_spell_argv_chars(int64_t);\n");
    }
    if (cg_used_builtins & (1 << BUILTIN_READ_FILE_CHARS)) {
        printf("static int64_t __rt_spell_read_file_chars(int64_t);\n");
    }
    if (cg_used_builtins & (1 << BUILTIN_IO_OK)) {
        printf("static int64_t __rt_spell_io_ok(void);\n");
    }
    if (cg_used_builtins & (1 << BUILTIN_WRITE_FILE_CHARS)) {
        printf("static int64_t __rt_spell_write_file_chars(int64_t, int64_t);\n");
    }
    if (cg_used_builtins & (1 << BUILTIN_STDERR_CHARS)) {
        printf("static int64_t __rt_spell_stderr_chars(int64_t);\n");
    }
    if (cg_used_builtins & (1 << BUILTIN_EXIT)) {
        printf("static int64_t __rt_spell_exit(int64_t);\n");
    }
    for (WrapSpec* w = wrap_specs; w; w = w->next) {
        printf("static int64_t __wrap_%s(int64_t", w->ext->name);
        for (int i = 0; i < w->ext->arity; i++) {
            printf(", int64_t");
        }
        printf(");\n");
    }
}

static void emit_int_decimal_digits(void) {
    printf("    uint64_t magnitude = n < 0 ? -(uint64_t)n : (uint64_t)n;\n");
    printf("    do {\n");
    printf("        uint64_t q = magnitude / 10;\n");
    printf("        *--p = '0' + (magnitude - q * 10);\n");
    printf("        magnitude = q;\n");
    printf("    } while (magnitude);\n");
    printf("    if (n < 0) *--p = '-';\n");
}

static void emit_rt_definitions(void) {
    if (cg_used_builtins & (1 << BUILTIN_PRINT_INT)) {
        printf("static int64_t __rt_spell_print_int(int64_t n) {\n");
        printf("    char buf[21];\n");
        printf("    char* p = buf + 20;\n");
        printf("    *p = 0;\n");
        emit_int_decimal_digits();
        printf("    puts(p);\n");
        printf("    return 0;\n");
        printf("}\n\n");
    }
    if (cg_used_builtins & ((1 << BUILTIN_CHAR_ARRAY_EQ) | (1 << BUILTIN_INT_ARRAY_EQ))) {
        // C バックエンドでは [char] の各要素も int64_t で格納する。
        printf("static int64_t __rt_spell_word_array_eq(int64_t a, int64_t b) {\n");
        printf("    const int64_t* left = (const int64_t*)(intptr_t)a;\n");
        printf("    const int64_t* right = (const int64_t*)(intptr_t)b;\n");
        printf("    return left[-1] == right[-1]\n");
        printf("        && (left[-1] == 0 || memcmp(left, right, (size_t)left[-1] * sizeof(*left)) == 0);\n");
        printf("}\n\n");
    }
    if (cg_used_builtins & (1 << BUILTIN_INT_TO_STR)) {
        Class* str_class = find_class("str", 3);
        int header = layout_array_header_bytes();
        printf("static int64_t __rt_spell_int_to_str(int64_t n) {\n");
        // C バックエンドの配列は [char] も1要素1ワードで格納する。
        printf("    int64_t buf[20];\n");
        printf("    int64_t* end = buf + 20;\n");
        printf("    int64_t* p = end;\n");
        emit_int_decimal_digits();
        printf("    size_t len = (size_t)(end - p);\n");
        printf("    size_t bytes = len * sizeof(*p);\n");
        printf("    int64_t* block = malloc(bytes + %d);\n", header);
        printf("    block[0] = len;\n");
        printf("    block[1] = len;\n");
        printf("    int64_t* chars = block + 2;\n");
        printf("    memcpy(chars, p, bytes);\n");
        printf("    char* str = malloc(%d);\n", layout_class_instance_bytes(str_class));
        printf("    *(int64_t*)(str + %d) = (int64_t)(intptr_t)chars;\n", str_class->fields->offset);
        printf("    return (int64_t)(intptr_t)str;\n");
        printf("}\n\n");
    }
    if (cg_used_copy_array) {
        // 配列ブロックの構造複製（step 82/96）。アセンブリ版
        // __rt_spell_copy_array の鏡像
        printf("static int64_t __rt_spell_copy_array(int64_t arr, int64_t depth) {\n");
        printf("    int64_t len = ((int64_t*)(intptr_t)arr)[-1];\n");
        printf("    int64_t* nb = (int64_t*)malloc(((uint64_t)len + 2ULL) * %dULL);\n", layout_word_bytes());
        printf("    nb[0] = len;\n");
        printf("    nb[1] = len;\n");
        printf("    for (int64_t i = 0; i < len; i++) {\n");
        printf("        nb[2 + i] = ((int64_t*)(intptr_t)arr)[i];\n");
        printf("    }\n");
        printf("    if (depth > 0) {\n");
        printf("        for (int64_t i = 0; i < len; i++) {\n");
        printf("            nb[2 + i] = __rt_spell_copy_array(nb[2 + i], depth - 1);\n");
        printf("        }\n");
        printf("    }\n");
        printf("    return (int64_t)(intptr_t)(nb + 2);\n");
        printf("}\n\n");
    }
    if (cg_used_free_array) {
        // 配列ブロックの決定的解放（step 101）。copy の鏡像
        printf("static void __rt_spell_free_array(int64_t arr, int64_t depth) {\n");
        printf("    if (arr == 0) return;\n");
        printf("    int64_t len = ((int64_t*)(intptr_t)arr)[-1];\n");
        printf("    if (depth > 0) {\n");
        printf("        for (int64_t i = 0; i < len; i++) {\n");
        printf("            __rt_spell_free_array(((int64_t*)(intptr_t)arr)[i], depth - 1);\n");
        printf("        }\n");
        printf("    }\n");
        printf("    free((void*)(intptr_t)(arr - %d));\n", layout_array_header_bytes());
        printf("}\n\n");
    }
    if (cg_used_append) {
        // append の成長（step 65）。容量内なら共有ヘッダの長さを増やし、
        // 超過時は新しいブロックへ移して対象スロットにだけ書き戻す。
        // realloc は使わない（アセンブリ版と同じ）
        printf("static int64_t __spell_append(int64_t* slot, int64_t val, int free_old) {\n");
        printf("    int64_t arr = *slot;\n");
        printf("    int64_t len = ((int64_t*)(intptr_t)arr)[-1];\n");
        printf("    int64_t cap = ((int64_t*)(intptr_t)arr)[-2];\n");
        printf("    if (len < cap) {\n");
        printf("        ((int64_t*)(intptr_t)arr)[len] = val;\n");
        printf("        ((int64_t*)(intptr_t)arr)[-1] = len + 1;\n");
        printf("        return len + 1;\n");
        printf("    }\n");
        printf("    int64_t ncap = cap * 2;\n");
        printf("    if (ncap < 8) ncap = 8;\n");
        printf("    int64_t* nb = (int64_t*)malloc((size_t)ncap * %d + %d);\n", layout_word_bytes(), layout_array_header_bytes());
        printf("    nb[0] = ncap;\n");
        printf("    nb[1] = len + 1;\n");
        printf("    memcpy(nb + 2, (void*)(intptr_t)arr, (size_t)len * %d);\n", layout_word_bytes());
        printf("    nb[2 + len] = val;\n");
        printf("    *slot = (int64_t)(intptr_t)(nb + 2);\n");
        printf("    if (free_old) {\n");
        printf("        free((void*)(intptr_t)(arr - 16));\n");
        printf("    }\n");
        printf("    return len + 1;\n");
        printf("}\n\n");
    }
    if (cg_used_builtins & ((1 << BUILTIN_ARGV_CHARS) | (1 << BUILTIN_READ_FILE_CHARS))) {
        printf("static int64_t __spell_empty_array(void) {\n");
        printf("    int64_t* b = (int64_t*)malloc(%d);\n", layout_array_header_bytes());
        printf("    b[0] = 0;\n");
        printf("    b[1] = 0;\n");
        printf("    return (int64_t)(intptr_t)(b + 2);\n");
        printf("}\n\n");
    }
    if (cg_used_builtins & ((1 << BUILTIN_READ_FILE_CHARS) | (1 << BUILTIN_WRITE_FILE_CHARS) | (1 << BUILTIN_STDERR_CHARS))) {
        // [int]（文字コード列）を NUL 終端のバイト列へ変換する
        printf("static char* __rt_spell_chars_to_bytes(int64_t arr, int64_t* out_len) {\n");
        printf("    int64_t len = ((int64_t*)(intptr_t)arr)[-1];\n");
        printf("    char* buf = (char*)malloc((size_t)len + 1);\n");
        printf("    for (int64_t i = 0; i < len; i++) {\n");
        printf("        buf[i] = (char)((int64_t*)(intptr_t)arr)[i];\n");
        printf("    }\n");
        printf("    buf[len] = 0;\n");
        printf("    *out_len = len;\n");
        printf("    return buf;\n");
        printf("}\n\n");
    }
    if (cg_used_builtins & (1 << BUILTIN_ARGC)) {
        printf("static int64_t __rt_spell_argc(void) {\n");
        printf("    return __spell_argc;\n");
        printf("}\n\n");
    }
    if (cg_used_builtins & (1 << BUILTIN_ARGV_CHARS)) {
        // argv[i] を文字コード配列として返す。範囲外は空配列
        printf("static int64_t __rt_spell_argv_chars(int64_t idx) {\n");
        printf("    if (!__spell_argv || idx < 0 || idx >= __spell_argc) {\n");
        printf("        return __spell_empty_array();\n");
        printf("    }\n");
        printf("    const char* s = __spell_argv[idx];\n");
        printf("    int64_t len = (int64_t)strlen(s);\n");
        printf("    int64_t* b = (int64_t*)malloc(((uint64_t)len + 2ULL) * %dULL);\n", layout_word_bytes());
        printf("    b[0] = len;\n");
        printf("    b[1] = len;\n");
        printf("    for (int64_t i = 0; i < len; i++) {\n");
        printf("        b[2 + i] = (unsigned char)s[i];\n");
        printf("    }\n");
        printf("    return (int64_t)(intptr_t)(b + 2);\n");
        printf("}\n\n");
    }
    if (cg_used_builtins & (1 << BUILTIN_READ_FILE_CHARS)) {
        // ファイル全体を文字コード配列として読む。成否は
        // __spell_io_status へ（1 = 読めた、0 = 失敗）。失敗時は空配列
        printf("static int64_t __rt_spell_read_file_chars(int64_t path) {\n");
        printf("    int64_t plen;\n");
        printf("    char* pbytes = __rt_spell_chars_to_bytes(path, &plen);\n");
        printf("    (void)plen;\n");
        printf("    FILE* fp = fopen(pbytes, \"rb\");\n");
        printf("    if (!fp) {\n");
        printf("        __spell_io_status = 0;\n");
        printf("        return __spell_empty_array();\n");
        printf("    }\n");
        printf("    char* buf = NULL;\n");
        printf("    int64_t n = 0;\n");
        printf("    int64_t cap = 0;\n");
        printf("    int c;\n");
        printf("    while ((c = fgetc(fp)) != EOF) {\n");
        printf("        if (n == cap) {\n");
        printf("            cap = cap ? cap * 2 : 256;\n");
        printf("            buf = (char*)realloc(buf, (size_t)cap);\n");
        printf("            if (!buf) {\n");
        printf("                fclose(fp);\n");
        printf("                __spell_io_status = 0;\n");
        printf("                return __spell_empty_array();\n");
        printf("            }\n");
        printf("        }\n");
        printf("        buf[n++] = (char)c;\n");
        printf("    }\n");
        printf("    int err = ferror(fp);\n");
        printf("    fclose(fp);\n");
        printf("    if (err) {\n");
        printf("        __spell_io_status = 0;\n");
        printf("        return __spell_empty_array();\n");
        printf("    }\n");
        printf("    __spell_io_status = 1;\n");
        printf("    int64_t* b = (int64_t*)malloc(((uint64_t)n + 2ULL) * %dULL);\n", layout_word_bytes());
        printf("    b[0] = n;\n");
        printf("    b[1] = n;\n");
        printf("    for (int64_t i = 0; i < n; i++) {\n");
        printf("        b[2 + i] = (unsigned char)buf[i];\n");
        printf("    }\n");
        printf("    return (int64_t)(intptr_t)(b + 2);\n");
        printf("}\n\n");
    }
    if (cg_used_builtins & (1 << BUILTIN_IO_OK)) {
        printf("static int64_t __rt_spell_io_ok(void) {\n");
        printf("    return __spell_io_status;\n");
        printf("}\n\n");
    }
    if (cg_used_builtins & (1 << BUILTIN_WRITE_FILE_CHARS)) {
        // 文字コード列をファイルへ書く。戻り値と __spell_io_status に
        // 成否（1 = 全部書けて閉じられた、0 = 失敗）
        printf("static int64_t __rt_spell_write_file_chars(int64_t path, int64_t content) {\n");
        printf("    int64_t plen;\n");
        printf("    int64_t clen;\n");
        printf("    char* pbytes = __rt_spell_chars_to_bytes(path, &plen);\n");
        printf("    char* cbytes = __rt_spell_chars_to_bytes(content, &clen);\n");
        printf("    (void)plen;\n");
        printf("    FILE* fp = fopen(pbytes, \"wb\");\n");
        printf("    if (!fp) {\n");
        printf("        __spell_io_status = 0;\n");
        printf("        return 0;\n");
        printf("    }\n");
        printf("    if (fwrite(cbytes, 1, (size_t)clen, fp) != (size_t)clen) {\n");
        printf("        fclose(fp);\n");
        printf("        __spell_io_status = 0;\n");
        printf("        return 0;\n");
        printf("    }\n");
        printf("    if (fclose(fp) != 0) {\n");
        printf("        __spell_io_status = 0;\n");
        printf("        return 0;\n");
        printf("    }\n");
        printf("    __spell_io_status = 1;\n");
        printf("    return 1;\n");
        printf("}\n\n");
    }
    if (cg_used_builtins & (1 << BUILTIN_STDERR_CHARS)) {
        // 文字コード列を fd 2（stderr）へ書く。全部書けるまで繰り返す
        printf("static int64_t __rt_spell_stderr_chars(int64_t arr) {\n");
        printf("    int64_t len;\n");
        printf("    char* bytes = __rt_spell_chars_to_bytes(arr, &len);\n");
        printf("    int64_t done = 0;\n");
        printf("    while (done < len) {\n");
        printf("        ssize_t w = write(2, bytes + done, (size_t)(len - done));\n");
        printf("        if (w <= 0) break;\n");
        printf("        done += w;\n");
        printf("    }\n");
        printf("    return done;\n");
        printf("}\n\n");
    }
    if (cg_used_builtins & (1 << BUILTIN_EXIT)) {
        // libc の exit を名前で呼ぶと、利用者が同名の関数を定義して
        // いた場合にそちらへ束縛されてしまうため、アセンブリ版と
        // 同じく fflush(NULL) の後に _exit で終わる
        printf("static int64_t __rt_spell_exit(int64_t code) {\n");
        printf("    fflush(NULL);\n");
        printf("    _exit((int)code);\n");
        printf("    return 0;\n");
        printf("}\n\n");
    }
    for (WrapSpec* w = wrap_specs; w; w = w->next) {
        printf("static int64_t __wrap_%s(int64_t _env", w->ext->name);
        for (int i = 0; i < w->ext->arity; i++) {
            printf(", int64_t _a%d", i);
        }
        printf(") {\n");
        printf("    (void)_env;\n");
        char** arg_names = malloc(sizeof(char*) * (size_t)(w->ext->arity ? w->ext->arity : 1));
        for (int i = 0; i < w->ext->arity; i++) {
            char* buf = malloc(32);
            snprintf(buf, 32, "_a%d", i);
            arg_names[i] = buf;
        }
        StrBuf sb;
        sb_init(&sb);
        sb_put(&sb, "    return ");
        sb_extern_call(&sb, w->ext, arg_names);
        sb_put(&sb, ";\n");
        printf("%s", sb.data);
        printf("}\n\n");
    }
}

// ---- 関数ごとの出力 ----

static void emit_function(Function* fn, bool has_init) {
    char* name = func_cname(fn);
    StrBuf sb;
    sb_init(&sb);
    // inline はヒント: 小さいメソッド（イテレータの __has_next__ /
    // __next__ 等）が呼び出しのまま残ると内側ループの費用になるため、
    // GCC のインライン化を促す。アドレスを取られる関数や再帰関数は
    // コンパイラが実体を出すので、意味は変わらない
    sb_printf(&sb, "static inline int64_t %s(int64_t _env", name);
    for (int i = 0; i < fn->nparams; i++) {
        sb_printf(&sb, ", int64_t _a%d", i);
    }
    sb_put(&sb, ") {");
    out("%s", sb.data);
    out_indent++;
    out("int64_t _f[%d];", layout_stack_words(fn->stack_size) + 2);
    out("int64_t _last = 0;");
    cg_current_fn = fn;
    cg_scopes = NULL;
    cg_scope_depth = 0;
    loop_scope_depth = 0;
    tmp_counter = 0;
    ptr_counter = 0;
    itr_counter = 0;
    current_env_offset = fn->is_lambda ? fn->env_offset : 0;
    if (fn_is_entry_main(fn) && has_init) {
        // トップレベル文（__spell_init）を本体の前に実行する
        // （アセンブリ版で main が __spell_init を呼ぶのと同じ）
        out("spell_entry_init(0);");
    }
    if (fn->is_lambda) {
        // 隠し引数の環境ポインタをフレームへ退避する
        out("_f[%d] = _env;", layout_frame_slot_index(fn->env_offset) - 1);
        if (fn->local_def_self_offset) {
            out("_f[%d] = (int64_t)(intptr_t)((int64_t*)(intptr_t)_env - 2);",
                layout_frame_slot_index(fn->local_def_self_offset) - 1);
        }
    }
    for (int i = 0; i < fn->nparams; i++) {
        out("_f[%d] = _a%d;", i, i);
    }
    // 引数の束縛コピー（step 96）: 配列型の引数は、呼び出し側と独立な
    // 複製をスロットへ戻してから本体に入る。メソッドの self は借用
    // としてコピーしない。型の分からない引数はコピーしない
    for (int i = 0; i < fn->nparams; i++) {
        if (fn->klass && i == 0) {
            continue;
        }
        Type* pt = fn->param_types[i];
        if (!pt || pt->kind != TY_ARRAY) {
            continue;
        }
        out("_f[%d] = __rt_spell_copy_array(_f[%d], %d);", i, i, copy_depth(pt));
    }
    // Drop（step 101）: ドロップ対象のローカルスロットを 0 で初期化する
    for (DropVar* dv = fn->drop_vars; dv; dv = dv->next) {
        if (dv->offset > layout_param_area_bytes(fn->nparams)) {
            out("_f[%d] = 0;", layout_frame_slot_index(dv->offset) - 1);
        }
    }
    for (Node* stmt = fn->body; stmt; stmt = stmt->next) {
        int t = emit_discard(stmt);
        out("_last = _t%d;", t);
    }
    if (fn->drop_vars) {
        // 末尾まで落ちた場合の終了時ドロップ（step 101）
        for (DropVar* dv = fn->drop_vars; dv; dv = dv->next) {
            if (dv->type && dv->type->kind == TY_CLASS) {
                continue;
            }
            out("__rt_spell_free_array(_f[%d], %d);", layout_frame_slot_index(dv->offset) - 1, copy_depth(dv->type));
        }
    }
    if (fn_is_entry_main(fn)) {
        // C の main と同じく、末尾まで落ちたら 0 を返す
        out("return 0;");
    } else {
        out("return _last;");
    }
    out_indent--;
    out("}");
    printf("\n");
}

static void emit_prototype(Function* fn) {
    char* name = func_cname(fn);
    StrBuf sb;
    sb_init(&sb);
    sb_printf(&sb, "static inline int64_t %s(int64_t", name);
    for (int i = 0; i < fn->nparams; i++) {
        sb_put(&sb, ", int64_t");
    }
    sb_put(&sb, ");");
    printf("%s\n", sb.data);
}

// その関数を出力対象にするか（codegen.c と同じ条件）
static bool fn_emitted(Function* fn) {
    if (fn->klass && fn->klass->tparam_count > 0) {
        return false;
    }
    return fn->reachable;
}

void codegen_c(Function* prog) {
    mark_reachable(prog);
    bool has_init = false;
    bool has_entry = false;
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn_is_entry_init(fn)) {
            has_init = true;
        }
        if (fn_is_entry_main(fn)) {
            has_entry = true;
        }
        if (!fn_emitted(fn)) {
            continue;
        }
        // 引数の束縛コピー（step 96）が複製ヘルパを使うかは、定義を
        // 出す前にプロトタイプが要るため、ここで先に集める
        // （codegen.c では生成時に使用ビットを立てる）
        for (int i = 0; i < fn->nparams; i++) {
            if (fn->klass && i == 0) {
                continue;
            }
            Type* pt = fn->param_types[i];
            if (pt && pt->kind == TY_ARRAY) {
                cg_used_copy_array = 1;
            }
        }
    }

    printf("/* spell -C で生成（step 103、C バックエンド） */\n");
    printf("#include <stdint.h>\n");
    printf("#include <stdlib.h>\n");
    printf("#include <stdio.h>\n");
    printf("#include <string.h>\n");
    printf("#include <unistd.h>\n");
    printf("#include <signal.h>\n");
    printf("\n");
    // tests/funcs.c の外部ヘルパ（型検査の署名表にあるもの）。
    // 利用者が同名の spell 関数を定義した場合はそちらが使われ、
    // この宣言は残るが衝突しない（spell 側は spell_f_ 接頭辞つき）
    printf("int ret3(void);\n");
    printf("int add(int, int);\n");
    printf("int sub(int, int);\n");
    printf("int add6(int, int, int, int, int, int);\n");
    printf("int sub6(int, int, int, int, int, int);\n");
    printf("\n");

    printf("static int64_t __spell_argc;\n");
    printf("static char** __spell_argv;\n");
    printf("static int64_t __spell_io_status;\n");
    if (globals) {
        for (LVar* var = globals; var; var = var->next) {
            char* g = global_cname(var->name, var->len);
            printf("static int64_t %s;\n", g);
        }
    }
    printf("\n");

    // Python 式の除算・剰余（床除算）。idiv / C の / は切り捨てなので、
    // 剰余が 0 でなく除数と符号が異なるときだけ直す（アセンブリ版の
    // emit_divmod_adjust と同じ調整）。0 除算と INT64_MIN / -1 は
    // C では未定義動作なので、明示的に SIGFPE を上げてアセンブリ版
    // （idiv のトラップ）と観測可能な挙動を一致させる
    printf("static inline int64_t __spell_div(int64_t a, int64_t b) {\n");
    printf("    if (b == 0 || (a == INT64_MIN && b == -1)) { raise(SIGFPE); abort(); }\n");
    printf("    int64_t q = a / b;\n");
    printf("    int64_t r = a %% b;\n");
    printf("    if (r != 0 && ((r ^ b) < 0)) q -= 1;\n");
    printf("    return q;\n");
    printf("}\n");
    printf("static inline int64_t __spell_mod(int64_t a, int64_t b) {\n");
    printf("    if (b == 0 || (a == INT64_MIN && b == -1)) { raise(SIGFPE); abort(); }\n");
    printf("    int64_t r = a %% b;\n");
    printf("    if (r != 0 && ((r ^ b) < 0)) r += b;\n");
    printf("    return r;\n");
    printf("}\n");
    // 添え字の回り込み（step 86）: 実効添え字は i % len（Python 式）。
    // アセンブリ版は範囲内・1周分のはみ出しを足し引きで処理するが、
    // 結果は剰余そのものなので、C では範囲内だけを1回の比較で
    // 通し、それ以外は剰余に落として結果を一致させる。長さ 0 の
    // ときは正規化しない（アセンブリ版と同じ）
    // シフト（step 169）: 量が負なら実行時エラー、64以上は
    // 左シフト 0 / 右シフト符号拡張（アセンブリ版と同じ意味論。
    // C のシフトは範囲外で未定義動作のため明示的に振り分ける。
    // 負数の右シフトは C では実装定義なので、正の値のシフトだけで
    // 算術シフトを組み立てる: a < 0 のとき -1 - ((-(a + 1)) >> b)
    // （Luna レビュー P3、step 169 追随）
    printf("static inline int64_t __spell_shl(int64_t a, int64_t b) {\n");
    printf("    if (b < 0) { fprintf(stderr, \"エラー: シフト量が負です\\n\"); exit(1); }\n");
    printf("    if (b >= 64) return 0;\n");
    printf("    return (int64_t)((uint64_t)a << b);\n");
    printf("}\n");
    printf("static inline int64_t __spell_shr(int64_t a, int64_t b) {\n");
    printf("    if (b < 0) { fprintf(stderr, \"エラー: シフト量が負です\\n\"); exit(1); }\n");
    printf("    if (b >= 64) return a < 0 ? -1 : 0;\n");
    printf("    return a >= 0 ? a >> b : -1 - ((-(a + 1)) >> b);\n");
    printf("}\n");
    printf("static inline int64_t __spell_idxw(int64_t base, int64_t i) {\n");
    printf("    int64_t len = ((int64_t*)(intptr_t)base)[-1];\n");
    printf("    if ((uint64_t)i >= (uint64_t)len && len != 0) {\n");
    printf("        i = __spell_mod(i, len);\n");
    printf("    }\n");
    printf("    return (int64_t)((uint64_t)base + (uint64_t)i * %dULL);\n", layout_word_bytes());
    printf("}\n");
    printf("\n");

    emit_rt_prototypes();
    printf("\n");
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn_emitted(fn)) {
            emit_prototype(fn);
        }
    }
    printf("\n");

    emit_rt_definitions();

    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn_emitted(fn)) {
            emit_function(fn, has_init);
        }
    }

    // プロセスの入口。argc / argv をプリミティブ用に退避し、
    // spell の main を呼ぶ（アセンブリ版でプロセス入口の main が
    // 担っていた役割）
    printf("int main(int argc, char** argv) {\n");
    printf("    __spell_argc = argc;\n");
    printf("    __spell_argv = argv;\n");
    if (has_entry) {
        printf("    return (int)spell_entry_main(0);\n");
    } else if (has_init) {
        printf("    spell_entry_init(0);\n");
        printf("    return 0;\n");
    } else {
        printf("    return 0;\n");
    }
    printf("}\n");
}
