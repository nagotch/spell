#define _GNU_SOURCE
// LLVM IR 出力器（--backend=llvm）。
//
// 型検査済みの AST から直接 .ll テキストを出す。現行の codegen.c（AST 直のスタックマシン
// 式アセンブリ生成）と並存し、既定は変えない。方針:
//  - ローカル変数はスロット（AST の offset）ごとに alloca し、mem2reg / SROA に任せる。
//  - 値は i64（整数・bool・inf）、double（float）、ptr（配列・クラス実体・関数値）。AST の型で決め、
//    食い違う箇所だけ ptrtoint / inttoptr で橋渡しする（型が分かる限り inttoptr は出さない）。
//  - 提出モードの仕様どおり、+ - * に nsw を付け、除算は素の sdiv（床除算の補正は select）。
//  - 書き換えの無い小さい value class は箱に入れず、値そのものを持つ（unbox.h）。
//  - ランタイムは C（runtime.c）で書き、ビルド時に runtime.ll へ。到達した関数だけを
//    出力の末尾へ連結する（append_runtime）。
//  - --debug と実行モードは、提出モードの停止を位置つきの検査に替え、実行位置を書き込む
//    （検査の地点と文言は現行のアセンブリ版に合わせる）。
//  - 未対応の構文は「LLVM バックエンド未対応: …」で止める（黙って誤った IR を出さない）。

#include "spell.h"
#include "run.h"
#include "runtime_abi.h"
#include "llvm/closures.h"
#include "llvm/nonneg.h"
#include "llvm/unbox.h"
#include <stdarg.h>
#include <unistd.h>

bool const_int_value(Node* node, long* out);

#define UNSUPPORTED_PREFIX "LLVM バックエンド未対応: "

// ---- 可変長バッファ ----

typedef struct {
    char* p;
    size_t n, cap;
} Buf;

static void buf_reserve(Buf* b, size_t extra) {
    if (b->n + extra + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->n + extra + 1) {
            cap *= 2;
        }
        b->p = realloc(b->p, cap);
        if (!b->p) {
            error_plain("メモリを確保できませんでした");
        }
        b->cap = cap;
    }
}

static void buf_putn(Buf* b, const char* s, size_t len) {
    buf_reserve(b, len);
    memcpy(b->p + b->n, s, len);
    b->n += len;
    b->p[b->n] = 0;
}

static void buf_puts(Buf* b, const char* s) { buf_putn(b, s, strlen(s)); }

static void buf_vprintf(Buf* b, const char* fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    int len = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    buf_reserve(b, (size_t)len);
    vsnprintf(b->p + b->n, (size_t)len + 1, fmt, ap);
    b->n += (size_t)len;
}

static void buf_printf(Buf* b, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    buf_vprintf(b, fmt, ap);
    va_end(ap);
}

static void unsupported(const char* fmt, ...) {
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    error_plain("%s%s", UNSUPPORTED_PREFIX, msg);
}

// ---- 値 ----
//
// t: 'i' = i64、'p' = ptr、'b' = i1（比較結果。必要になるまで zext しない）、
//    '1' = 箱に入れない value class の値（1 語。IR では i64）、
//    '2' = 同じく 2 語（IR では { i64, i64 }。float はビット列のまま持つ）

typedef struct {
    char s[40];
    char t;
    bool local_slot; // ポインタがこの関数の alloca を直接指す
} V;

static V v_const(long x) {
    V v = {.t = 'i'};
    snprintf(v.s, sizeof(v.s), "%ld", x);
    return v;
}

static V v_float(double x) {
    V v = {.t = 'd'};
    uint64_t bits;
    memcpy(&bits, &x, sizeof(bits));
    snprintf(v.s, sizeof(v.s), "0x%016llX", (unsigned long long)bits);
    return v;
}

static V v_null(void) {
    V v = {.t = 'p'};
    strcpy(v.s, "null");
    return v;
}

static bool v_is_const(V v, long* out) {
    if (v.t != 'i') {
        return false;
    }
    char* end;
    long x = strtol(v.s, &end, 10);
    if (*end || v.s[0] == '%') {
        return false;
    }
    *out = x;
    return true;
}

static bool is_value_kind(char k) { return k == '1' || k == '2'; }

static const char* kind_ty(char k) {
    switch (k) {
        case '2': return "{ i64, i64 }";
        case 'p': return "ptr";
        case 'b': return "i1";
        case 'd': return "double";
        case 'w': return "i32";
        default: return "i64";
    }
}

// ---- 型 → 値の種別 ----

static char llkind(Type* t) {
    if (!t) {
        return 'i';
    }
    switch (t->kind) {
        case TY_FLOAT: return 'd';
        case TY_ARRAY:
        case TY_TUPLE:
        case TY_FUNC:
        case TY_ADDR:
            return 'p';
        case TY_CLASS: {
            if (class_has_lang(t->klass, "bool")) {
                return 'i';
            }
            int words = unbox_words(t);
            return words == 2 ? '2' : words == 1 ? '1' : 'p';
        }
        default:
            return 'i';
    }
}

// 多重代入などの退避スロットは型を持たない
static bool untyped(Type* t) { return !t || t->kind == TY_UNKNOWN || t->kind == TY_VAR; }

// ---- モジュール全体の状態 ----

typedef struct {
    Function* fn;
    int id;
    bool as_value;
} FnEntry;

typedef struct {
    char* name;
    int len;
    int id;
    char kind;
} GvarEntry;

static Function* prog_head;
static Buf out_fns;     // 関数定義
static Buf out_globals; // グローバル変数・文字列リテラル
static FnEntry* fn_table;
static int fn_count, fn_cap;
static int fn_done;     // fn_table[0 .. fn_done) は出力済み
static GvarEntry* gv_table;
static int gv_count, gv_cap;
static bool* lit_done;
static int zero_lit;
static int range_shape_count;
static int uid;         // 一時値・ラベルの通し番号
static bool debug_checks;   // --debug と実行モード
static bool run_location;   // 実行モード: 実行位置を親プロセスと共有する
static const char** site_files; // エラー地点の標準ライブラリ側のファイル名（@file%d）
static int site_file_count, site_file_cap;

static int fn_id(Function* fn) {
    for (int i = 0; i < fn_count; i++) {
        if (fn_table[i].fn == fn) {
            return fn_table[i].id;
        }
    }
    if (fn_count == fn_cap) {
        fn_cap = fn_cap ? fn_cap * 2 : 64;
        fn_table = realloc(fn_table, sizeof(*fn_table) * (size_t)fn_cap);
    }
    fn_table[fn_count].fn = fn;
    fn_table[fn_count].id = fn_count;
    fn_table[fn_count].as_value = false;
    return fn_table[fn_count++].id;
}

static bool is_fn_named(Function* fn, const char* name) {
    return !fn->klass && !fn->name_tok && (size_t)fn->len == strlen(name)
        && !memcmp(fn->name, name, (size_t)fn->len);
}

static bool is_prelude_init(Function* fn) { return is_fn_named(fn, "__spell_prelude_init"); }

// 利用者のコードも main を呼ぶ。本体はふつうの関数として出し、@main はそれを呼ぶ
static bool main_reentrant;

// main の本体が、そのままプロセスの入口になるか
static bool is_entry(Function* fn) { return function_is_main(fn) && !main_reentrant; }

// ---- 関数ごとの状態 ----

typedef struct {
    int offset;
    char kind;
    bool drop_initialized;
    bool wide;          // 2 語の値を置くことがある（alloca の大きさ）
    bool holds_wide;    // 直近に型つきで使った（型の無い格納なら置いた）値が 2 語
} Slot;

typedef struct Scope Scope;
struct Scope {
    DropVar* drops;
    Scope* parent;
};

typedef struct Loop Loop;
struct Loop {
    int brk, cont;
    Scope* scope;
    Loop* next;
};

static Function* cur_fn;
static bool unchecked_index; // cur_fn の添え字は検査しない
static Buf entry_buf; // alloca
static Buf body_buf;
static V pending_clear; // 次の命令が読む前に上書きするなら出さない
static size_t prelude_call_start, prelude_call_size;
static bool prelude_call_in_body;
static bool prelude_called_directly;
static Slot* slots;
static int slot_count, slot_cap;
static PtrMap slot_indices; // オフセットから、出力順の配列の位置を引く
static bool terminated;
static int cur_label;
static int entry_label;
static Loop* loops;
static Scope* scope;
static char cur_ret; // 'v' = void、'i'、'p'、'4' = main の i32
static bool saved_location; // この関数が入口で実行位置を退避したか

// 比較とハッシュに利用者の定義が入らない型か
static bool builtin_ordered(Type* t) {
    if (!t) {
        return false;
    }
    switch (t->kind) {
        case TY_INT:
        case TY_I32:
        case TY_U8:
        case TY_CHAR:
        case TY_INF:
        case TY_FLOAT:
            return true;
        case TY_ARRAY:
            return builtin_ordered(t->elem);
        case TY_TUPLE:
            for (int i = 0; i < t->count; i++) {
                if (!builtin_ordered(t->elems[i])) {
                    return false;
                }
            }
            return true;
        case TY_CLASS:
            return is_str_type(t) || class_has_lang(t->klass, "bool");
        default:
            return false;
    }
}

// `#[unchecked]` の関数の添え字を検査なしにするか。第 1 型引数（配列の要素型・
// Dict のキー型）に利用者の `__lt__` や `__eq__` があると、比較が矛盾して
// 範囲外へ出うるので、検査を残す。型引数の無いクラス（Range・SegTreeBeats）は
// 利用者の比較が入らない
static bool index_unchecked(Function* fn) {
    if (!fn || !fn->attr_unchecked || debug_checks) {
        return false;
    }
    return !fn->klass || !fn->klass->targ_count || builtin_ordered(fn->klass->targs[0]);
}

static void fn_begin(Function* fn) {
    cur_fn = fn;
    unchecked_index = index_unchecked(fn);
    entry_buf.n = 0;
    body_buf.n = 0;
    pending_clear = (V){0};
    if (entry_buf.p) entry_buf.p[0] = 0;
    if (body_buf.p) body_buf.p[0] = 0;
    slot_count = 0;
    ptr_map_free(&slot_indices);
    terminated = false;
    loops = NULL;
    scope = NULL;
    saved_location = false;
    entry_label = cur_label = uid++;
    nonneg_analyze(NULL);
}

static int new_id(void) { return uid++; }

static bool clear_is_pending(V place) {
    return place.local_slot && !strcmp(pending_clear.s, place.s);
}

static void flush_pending_clear(void) {
    if (pending_clear.local_slot) {
        buf_printf(&body_buf, "  store ptr zeroinitializer, ptr %s\n", pending_clear.s);
        pending_clear = (V){0};
    }
}

static void emit_label(int id) {
    flush_pending_clear();
    buf_printf(&body_buf, "L%d:\n", id);
    terminated = false;
    cur_label = id;
}

static void ensure_open(void) {
    if (terminated) {
        // 到達不能なコードにも所属ブロックが要る
        emit_label(new_id());
    }
}

static void ln(const char* fmt, ...) {
    ensure_open();
    flush_pending_clear();
    va_list ap;
    va_start(ap, fmt);
    buf_puts(&body_buf, "  ");
    buf_vprintf(&body_buf, fmt, ap);
    buf_puts(&body_buf, "\n");
    va_end(ap);
}

static void term(const char* fmt, ...) {
    ensure_open();
    flush_pending_clear();
    va_list ap;
    va_start(ap, fmt);
    buf_puts(&body_buf, "  ");
    buf_vprintf(&body_buf, fmt, ap);
    buf_puts(&body_buf, "\n");
    va_end(ap);
    terminated = true;
}

static void br(int label) { term("br label %%L%d", label); }

static V tmp(char kind) {
    V v = {.t = kind};
    snprintf(v.s, sizeof(v.s), "%%t%d", new_id());
    return v;
}

// ---- 種別の変換 ----

static V coerce(V v, char want);

static V v_zero(char kind) {
    V v = kind == 'p' ? v_null() : kind == 'd' ? v_float(0.0) : v_const(0);
    if (kind == '2') {
        strcpy(v.s, "zeroinitializer");
    }
    v.t = kind;
    return v;
}

// 値で持つ value class とポインタの取り違えは、黙って誤った IR になるので止める
static V coerce_value(V v, char want) {
    if (want == '1') {
        if (v.t == 'b') {
            V r = tmp('1');
            ln("%s = zext i1 %s to i64", r.s, v.s);
            return r;
        }
        if (v.t == 'i') {
            v.t = '1';
            return v;
        }
    } else if (v.t == '1' && (want == 'i' || want == 'w')) {
        v.t = 'i';
        return want == 'i' ? v : coerce(v, want);
    }
    if (v.t == 'p' && !strcmp(v.s, "null") && is_value_kind(want)) {
        return v_zero(want);
    }
    unsupported("値クラスの値の変換（%c から %c）", v.t, want);
    return v;
}

static V coerce(V v, char want) {
    if (v.t == want) {
        return v;
    }
    if (is_value_kind(v.t) || is_value_kind(want)) {
        return coerce_value(v, want);
    }
    V r = tmp(want);
    if (want == 'i') {
        if (v.t == 'b') {
            ln("%s = zext i1 %s to i64", r.s, v.s);
        } else if (v.t == 'w') {
            ln("%s = sext i32 %s to i64", r.s, v.s);
        } else if (v.t == 'd') {
            // x86-64 の cvttsd2si と同じ範囲外・NaN の結果。
            V lo = tmp('b'), hi = tmp('b'), ok = tmp('b'), n = tmp('i');
            ln("%s = fcmp oge double %s, 0xC3E0000000000000", lo.s, v.s);
            ln("%s = fcmp olt double %s, 0x43E0000000000000", hi.s, v.s);
            ln("%s = and i1 %s, %s", ok.s, lo.s, hi.s);
            ln("%s = fptosi double %s to i64", n.s, v.s);
            ln("%s = select i1 %s, i64 %s, i64 -9223372036854775808", r.s, ok.s, n.s);
        } else {
            if (!strcmp(v.s, "null")) {
                return v_const(0);
            }
            ln("%s = ptrtoint ptr %s to i64", r.s, v.s);
        }
    } else if (want == 'w') {
        v = coerce(v, 'i');
        ln("%s = trunc i64 %s to i32", r.s, v.s);
    } else if (want == 'd') {
        v = coerce(v, 'i');
        ln("%s = sitofp i64 %s to double", r.s, v.s);
    } else if (want == 'p') {
        long c;
        if (v_is_const(v, &c) && c == 0) {
            return v_null();
        }
        if (v.t == 'b') {
            V t = coerce(v, 'i');
            ln("%s = inttoptr i64 %s to ptr", r.s, t.s);
        } else {
            ln("%s = inttoptr i64 %s to ptr", r.s, v.s);
        }
    } else {
        if (v.t == 'p') {
            ln("%s = icmp ne ptr %s, null", r.s, v.s);
        } else {
            ln("%s = icmp ne i64 %s, 0", r.s, v.s);
        }
    }
    return r;
}

static V as_i(V v) { return coerce(v, 'i'); }
static V as_p(V v) { return coerce(v, 'p'); }
static V as_b(V v) { return coerce(v, 'b'); }

// ---- 2 語の値の格納 ----
//
// 2 語の value class は、ローカル・引数・戻り値・グローバル・配列要素では値そのもの
// （16 バイト）を置く。成分が 1 語ずつのレコード（タプル・クラス・enum・クロージャ環境）
// では、同じレコードの末尾に 16 バイトを足し、語スロットにはその場所を置く。
// 型検査器が決めた成分のオフセットは変わらない。

static bool is_wide(Type* type) { return llkind(type) == '2'; }

static int wide_bytes(void) { return 2 * layout_word_bytes(); }

static int elem_stride(Type* array) {
    return array && array->kind == TY_ARRAY && is_wide(array->elem)
        ? wide_bytes() : layout_array_elem_stride(array);
}

static int tuple_bytes(Type* type) {
    if (!type || type->kind != TY_TUPLE) {
        return layout_word_bytes();
    }
    int bytes = type->count * layout_word_bytes();
    for (int i = 0; i < type->count; i++) {
        Type* elem = type->elems[i];
        bytes += elem->kind == TY_TUPLE ? tuple_bytes(elem) : is_wide(elem) ? wide_bytes() : 0;
    }
    return bytes;
}

// 子タプルのレコードは成分スロットの後ろに並ぶ
static int tuple_child_offset(Type* type, int index) {
    int offset = type->count * layout_word_bytes();
    for (int i = 0; i < index; i++) {
        if (type->elems[i]->kind == TY_TUPLE) {
            offset += tuple_bytes(type->elems[i]);
        }
    }
    return offset;
}

// 2 語の成分の実体は、子タプルのレコードのさらに後ろに並ぶ
static int tuple_wide_offset(Type* type, int index) {
    int offset = tuple_child_offset(type, type->count);
    for (int i = 0; i < index; i++) {
        if (is_wide(type->elems[i])) {
            offset += wide_bytes();
        }
    }
    return offset;
}

// field の実体の位置。field が NULL なら実体全体の大きさ
static int field_wide_offset(Class* klass, const Field* field) {
    int offset = layout_class_instance_bytes(klass);
    for (Field* f = klass->fields; f && f != field; f = f->next) {
        if (is_wide(f->type)) {
            offset += wide_bytes();
        }
    }
    return offset;
}

// variant の index 番目より前にある、2 語の中身の数
static int enum_wide_before(Type* type, EnumVariant* variant, int index) {
    int count = 0;
    for (int i = 0; i < index; i++) {
        count += is_wide(enum_payload_type(type, variant, i));
    }
    return count;
}

static int enum_wide_offset(Type* type, Class* klass, EnumVariant* variant, int index) {
    return layout_class_instance_bytes(klass)
        + enum_wide_before(type, variant, index) * wide_bytes();
}

static int instance_bytes(Type* type, Class* klass) {
    if (!klass) {
        return layout_class_instance_bytes(klass);
    }
    if (type_is_enum_class(type)) {
        int most = 0;
        for (EnumVariant* variant = klass->variants; variant; variant = variant->next) {
            int count = enum_wide_before(type, variant, variant->npayload);
            if (count > most) most = count;
        }
        return layout_class_instance_bytes(klass) + most * wide_bytes();
    }
    return field_wide_offset(klass, NULL);
}

// ---- スロット（ローカル変数） ----

static const void* slot_key(int offset) {
    return (const void*)((intptr_t)offset * 2 + 1);
}

static Slot* find_slot(int offset) {
    uintptr_t index = (uintptr_t)ptr_map_get(&slot_indices, slot_key(offset));
    return index ? &slots[index - 1] : NULL;
}

static Slot* get_slot(int offset, char kind) {
    Slot* s = find_slot(offset);
    if (s) {
        return s;
    }
    if (slot_count == slot_cap) {
        slot_cap = slot_cap ? slot_cap * 2 : 32;
        slots = realloc(slots, sizeof(*slots) * (size_t)slot_cap);
    }
    s = &slots[slot_count++];
    ptr_map_put(&slot_indices, slot_key(offset), (void*)(uintptr_t)slot_count);
    *s = (Slot){.offset = offset, .kind = kind == 'b' ? 'i' : kind};
    return s;
}

// スロットの alloca は、使う幅がすべて決まってから entry の先頭に並べる
static void emit_slot_allocas(Buf* out) {
    for (int i = 0; i < slot_count; i++) {
        char kind = slots[i].wide ? '2' : slots[i].kind;
        buf_printf(out, "  %%s%d = alloca %s, align 8\n", slots[i].offset, kind_ty(kind));
    }
}

static V slot_ptr(int offset, char kind) {
    Slot* s = get_slot(offset, kind);
    s->wide |= kind == '2';
    V v = {.t = 'p', .local_slot = true};
    snprintf(v.s, sizeof(v.s), "%%s%d", s->offset);
    return v;
}

// rw 引数のスロットには呼び出し側の場所のアドレスが入っている
static bool is_rw_param(Node* n) {
    if (!n || n->kind != ND_LVAR || !cur_fn) {
        return false;
    }
    int idx = layout_param_index(n->offset);
    return idx >= 0 && idx < cur_fn->nparams && idx < MAX_PARAMS
        && (cur_fn->param_borrow[idx] == BORROW_RW || (idx == 0 && unbox_is_init(cur_fn)));
}

// ---- 関数名・グローバル ----

static void fn_name(Buf* b, Function* fn) {
    int id = fn_id(fn);
    buf_printf(b, "@f%d", id);
}

static char param_kind(Function* fn, int i) {
    // 値で持つクラスの __init__ は、初期化する実体の場所を受け取る
    if (fn->param_borrow[i] == BORROW_RW || (i == 0 && unbox_is_init(fn))) {
        return 'p';
    }
    Type* t = fn->param_types[i];
    if (!t && fn->klass && i == 0) {
        return 'p';
    }
    return llkind(t);
}

static char ret_kind(Function* fn) {
    Type* t = fn->return_type;
    if (!t || t->kind == TY_VOID) {
        return 'v';
    }
    return llkind(t);
}

static int gvar_id(Node* n) {
    for (int i = 0; i < gv_count; i++) {
        if (gv_table[i].len == n->len && !memcmp(gv_table[i].name, n->name, (size_t)n->len)) {
            return i;
        }
    }
    if (gv_count == gv_cap) {
        gv_cap = gv_cap ? gv_cap * 2 : 32;
        gv_table = realloc(gv_table, sizeof(*gv_table) * (size_t)gv_cap);
    }
    Type* t = find_global_type(n);
    if (!t || t->kind == TY_UNKNOWN) {
        t = n->type;
    }
    GvarEntry* g = &gv_table[gv_count];
    g->name = n->name;
    g->len = n->len;
    g->id = gv_count;
    g->kind = llkind(t);
    if (global_tuple_inline(n)) {
        buf_printf(&out_globals, "@g%d = internal global { ptr, [%d x i64] } zeroinitializer, align 8\n",
            g->id, t->count);
    } else if (g->kind == 'p') {
        buf_printf(&out_globals, "@g%d = internal global ptr null, align 8\n", g->id);
    } else {
        buf_printf(&out_globals, "@g%d = internal global %s zeroinitializer, align 8\n",
            g->id, kind_ty(g->kind));
    }
    return gv_count++;
}

static bool gvar_known(Node* n) {
    for (int i = 0; i < gv_count; i++) {
        if (gv_table[i].len == n->len && !memcmp(gv_table[i].name, n->name, (size_t)n->len)) {
            return true;
        }
    }
    return false;
}

// ---- ランタイム呼び出し ----

static V rt_call(char ret, const char* name, const char* argfmt, ...) {
    // argfmt は "i" / "p" の並び。可変引数は V
    va_list ap;
    va_start(ap, argfmt);
    char args[256] = "";
    for (const char* c = argfmt; *c; c++) {
        V a = va_arg(ap, V);
        a = coerce(a, *c);
        char one[96];
        snprintf(one, sizeof(one), "%s%s %s", args[0] ? ", " : "", kind_ty(*c), a.s);
        strcat(args, one);
    }
    va_end(ap);
    if (ret == 'v') {
        ln("call void @%s(%s)", name, args);
        return v_const(0);
    }
    V r = tmp(ret);
    ln("%s = call %s @%s(%s)", r.s, kind_ty(ret), name, args);
    return r;
}

static void rt_noreturn(const char* name) {
    term("call void @%s()", name);
    buf_puts(&body_buf, "  unreachable\n");
}

// ---- --debug と実行モードの位置と検査 ----

// ファイル名の定数を out へ定義する
static void define_string(Buf* out, const char* name, const char* text) {
    size_t len = strlen(text);
    buf_printf(out, "@%s = private constant [%zu x i8] c\"", name, len + 1);
    for (size_t i = 0; i < len; i++) {
        buf_printf(out, "\\%02X", (unsigned char)text[i]);
    }
    buf_puts(out, "\\00\"\n");
}

// 現在の関数のエラー地点が指すファイル名
static V site_file(void) {
    V v = {.t = 'p'};
    if (!cur_fn->from_prelude) {
        strcpy(v.s, "@spell_user_file");
        return v;
    }
    const char* file = cur_fn->src_file ? cur_fn->src_file : spell_prelude_src_name;
    int id = 0;
    while (id < site_file_count && strcmp(site_files[id], file)) {
        id++;
    }
    if (id == site_file_count) {
        if (site_file_count == site_file_cap) {
            site_file_cap = site_file_cap ? 2 * site_file_cap : 8;
            site_files = realloc(site_files, sizeof(*site_files) * (size_t)site_file_cap);
        }
        site_files[site_file_count++] = file;
        char name[32];
        snprintf(name, sizeof(name), "file%d", id);
        define_string(&out_globals, name, file);
    }
    snprintf(v.s, sizeof(v.s), "@file%d", id);
    return v;
}

static int token_line(Token* tok) { return tok ? tok->line : 0; }

// エラー地点。ここでブロックは閉じる
static void debug_error(Token* tok, SpellErrorKind kind) {
    V file = site_file();
    term("call void @spell_debug_error(i64 %d, ptr %s, i64 %d, i64 %d)", (int)kind, file.s,
        token_line(tok), cur_fn->from_prelude ? 1 : 0);
    buf_puts(&body_buf, "  unreachable\n");
}

// bad なら実行時エラーにする。debug では node の位置を付け、提出モードでは submit_fn を呼ぶ
static void fail_if(V bad_cond, Node* node, SpellErrorKind kind, const char* submit_fn) {
    int bad = new_id(), good = new_id();
    term("br i1 %s, label %%L%d, label %%L%d", bad_cond.s, bad, good);
    emit_label(bad);
    if (debug_checks) {
        debug_error(node ? node->tok : NULL, kind);
    } else {
        rt_noreturn(submit_fn);
    }
    emit_label(good);
}

// 実行位置を書く（文と呼び出しの直前）。--debug の -o では呼び出し元の行（@spell_user_line）
// だけを持つ。実行モードではシグナルや強制終了で親が読むので、書き込みを省かせない
static void emit_location(Token* tok) {
    if (!debug_checks || !cur_fn || !tok || tok->line <= 0) {
        return;
    }
    bool prelude = cur_fn->from_prelude;
    if (!run_location) {
        if (!prelude) {
            ln("store i32 %d, ptr @spell_user_line", tok->line);
        }
        return;
    }
    unsigned site = (unsigned)tok->line;
    if (prelude) {
        site |= SPELL_RUN_PRELUDE_BIT
            | (spell_run_module_index(cur_fn->src_file) << SPELL_RUN_MODULE_SHIFT);
    }
    V location = tmp('p');
    ln("%s = load ptr, ptr @spell_location", location.s);
    if (!prelude) {
        V line = tmp('p');
        ln("%s = getelementptr inbounds i8, ptr %s, i64 4", line.s, location.s);
        ln("store volatile i32 %d, ptr %s", tok->line, line.s);
    }
    ln("store volatile i32 %d, ptr %s", (int)site, location.s);
}

// 利用者の関数は入口の実行位置を退避し、戻るときに復元する（呼び出し元の行を保つ）
static void save_location(void) {
    saved_location = true;
    buf_puts(&entry_buf, "  %saved_location = alloca i64, align 8\n");
    V value = tmp('i');
    if (run_location) {
        V place = tmp('p');
        ln("%s = load ptr, ptr @spell_location", place.s);
        ln("%s = load volatile i64, ptr %s", value.s, place.s);
        ln("store i64 %s, ptr %%saved_location", value.s);
    } else {
        ln("%s = load i32, ptr @spell_user_line", value.s);
        ln("store i32 %s, ptr %%saved_location", value.s);
    }
}

static void restore_location(void) {
    if (!saved_location) {
        return;
    }
    V value = tmp('i');
    if (run_location) {
        V place = tmp('p');
        ln("%s = load i64, ptr %%saved_location", value.s);
        ln("%s = load ptr, ptr @spell_location", place.s);
        ln("store volatile i64 %s, ptr %s", value.s, place.s);
    } else {
        ln("%s = load i32, ptr %%saved_location", value.s);
        ln("store i32 %s, ptr @spell_user_line", value.s);
    }
}

// ---- 前方宣言 ----

static V gen_expr(Node* n);
static V gen_expr_checked(Node* n);
static V gen_cond(Node* n);
static void gen_stmt(Node* n);
static void gen_stmt_body(Node* n);
static V gen_newarray(Node* node);
static V gen_place(Node* n, char* kind);
static V load_place(V ptr, char kind);
static V copy_value(V value, Type* type);
static V copy_value_as(V value, Type* type, int category);
static bool can_drop(Type* type);
static void drop_value(V value, Type* type);
static V value_helper(Type* type, bool drop);
static void clear_place(V place, char kind);
static V flag_place(int offset);
bool expr_is_fresh(Node* expr);

static V byte_addr(V ptr, long offset) {
    if (offset == 0) {
        return as_p(ptr);
    }
    V addr = tmp('p');
    ln("%s = getelementptr i8, ptr %s, i64 %ld", addr.s, as_p(ptr).s, offset);
    return addr;
}

static void store_place(V addr, char kind, V value) {
    value = coerce(value, kind);
    if (kind == 'p' && clear_is_pending(addr)) {
        pending_clear = (V){0};
    }
    ln("store %s %s, ptr %s", kind_ty(kind), value.s, addr.s);
}

// 語スロット addr に入った type の値の場所
static V slot_value(V addr, Type* type) {
    return is_wide(type) ? load_place(addr, 'p') : addr;
}

// 作ったばかりのレコードの語スロットに値を置く。2 語の値はレコードの
// payload バイト目へ書き、スロットにはその場所を置く
static void slot_init(V record, int slot, int payload, Type* type, V value) {
    V place = byte_addr(record, slot);
    if (is_wide(type)) {
        V data = byte_addr(record, payload);
        store_place(place, 'p', data);
        place = data;
    }
    store_place(place, llkind(type), value);
}

static V stack_record(int bytes) {
    V ptr = tmp('p');
    buf_printf(&entry_buf, "  %s = alloca [%d x i8], align 8\n", ptr.s, bytes);
    return ptr;
}

static V heap_record(int bytes) {
    return rt_call('p', "spell_record_alloc", "i", v_const(bytes));
}

static V inst_record(int bytes) {
    return rt_call('p', "spell_inst_alloc", "i", v_const(bytes));
}

// SPELL_COUNT_TUPLE_ALLOCS 有効時だけ、asm 版と同じ分類でタプルレコードの確保を数える。
static bool count_tuple_allocs;

static void count_tuple_slot(V slot) {
    V old = tmp('i'), next = tmp('i');
    ln("%s = load i64, ptr %s", old.s, slot.s);
    ln("%s = add i64 %s, 1", next.s, old.s);
    ln("store i64 %s, ptr %s", next.s, slot.s);
}

static V heap_tuple(Type* type, int category) {
    V result = heap_record(tuple_bytes(type));
    if (count_tuple_allocs) {
        count_tuple_slot(byte_addr((V){.t = 'p', .s = "@tuple_counts"},
            category * layout_word_bytes()));
    }
    return result;
}

// 型ごとの複製ヘルパは共用するので、分類は呼ぶ側がグローバルに置く。
static void set_copy_category(int category) {
    if (count_tuple_allocs) {
        ln("store i64 %d, ptr @tuple_category", category);
    }
}

static void record_move(V dest, V src, int bytes) {
    rt_call('v', "spell_record_move", "ppi", dest, src, v_const(bytes));
}

static bool is_inline_tuple(Type* type) {
    return type && type->kind == TY_TUPLE && type_inline_eligible(type);
}

static V closure_ptr(void) { return (V){.t = 'p', .s = "%closure"}; }

static Capture* find_capture(int offset) {
    for (Capture* c = cur_fn->captures; c; c = c->next) {
        if (c->env_offset == offset) {
            return c;
        }
    }
    return NULL;
}

static V capture_place(Capture* capture) {
    V p = byte_addr(closure_ptr(), layout_word_bytes() + capture->env_byte_offset);
    return capture->by_ref || is_wide(capture->type) ? load_place(p, 'p') : p;
}

static bool tuple_boxed(Node* node) {
    if (!node || !is_inline_tuple(node->type)) {
        return false;
    }
    switch (node->kind) {
        case ND_TBOX: return true;
        case ND_TUPLE:
        case ND_TCOPY: return !node->temp_offset;
        case ND_MEMBER: if (!node->func) return false; /* fall through */
        case ND_VCALL:
        case ND_MCALL:
        case ND_FUNCALL: return !node->temp_offset || (node->func && node->func->ret_boundary_box);
        default: return false;
    }
}

static void discard_tuple_box(Node* node, V value) {
    if (tuple_boxed(node)) {
        rt_call('v', "spell_record_free", "p", value);
    }
}

static bool is_unit(Type* t) { return !t || t->kind == TY_VOID; }

// ---- 配列の補助 ----

static bool elem_supported(Type* arr) {
    return arr && arr->kind == TY_ARRAY && arr->elem;
}

static Type* index_array_type(Node* node) {
    Node* source = node->left_child;
    Type* base = source->type;
    // str の反復の書き戻しが合成する `_chars[0]` には型が無い。要素は 1 バイト。
    if (!base && source->kind == ND_MEMBER && source->len == 6 && !memcmp(source->name, "_chars", 6)) {
        return array_type(&ty_char);
    }
    // ループの書き戻しが合成する退避スロットには型が無い場合がある。
    return elem_supported(base) ? base : array_type(node->type ? node->type : &ty_unknown);
}

static V array_len(V arr) {
    V p = tmp('p');
    ln("%s = getelementptr inbounds i8, ptr %s, i64 -8", p.s, as_p(arr).s);
    V l = tmp('i');
    ln("%s = load i64, ptr %s", l.s, p.s);
    return l;
}

static void fit_array_capacity(V arr) {
    // A later borrowed iteration can observe whether an append fits in
    // capacity. Preserve the original growth point without reallocating.
    V len = array_len(arr);
    int offset = layout_array_cap_offset() - layout_array_header_bytes();
    store_place(byte_addr(arr, offset), 'i', len);
}

static V load_elem(Type* arr_type, V ptr) {
    if (is_inline_tuple(arr_type->elem)) {
        return ptr;
    }
    int es = elem_stride(arr_type);
    char k = llkind(arr_type->elem);
    V r = tmp(k);
    if (es == 1) {
        V b = tmp('i');
        ln("%s = load i8, ptr %s", b.s, ptr.s);
        ln("%s = zext i8 %s to i64", r.s, b.s);
    } else if (es == 4) {
        V b = tmp('i');
        ln("%s = load i32, ptr %s", b.s, ptr.s);
        ln("%s = sext i32 %s to i64", r.s, b.s);
    } else {
        ln("%s = load %s, ptr %s", r.s, kind_ty(k), ptr.s);
    }
    return r;
}

static void store_elem(Type* arr_type, V ptr, V val) {
    if (is_inline_tuple(arr_type->elem)) {
        record_move(ptr, val, layout_tuple_record_bytes(arr_type->elem));
        return;
    }
    int es = elem_stride(arr_type);
    char k = llkind(arr_type->elem);
    if (es == 1) {
        V t = tmp('i');
        ln("%s = trunc i64 %s to i8", t.s, as_i(val).s);
        ln("store i8 %s, ptr %s", t.s, ptr.s);
    } else if (es == 4) {
        V t = tmp('i');
        ln("%s = trunc i64 %s to i32", t.s, as_i(val).s);
        ln("store i32 %s, ptr %s", t.s, ptr.s);
    } else {
        val = coerce(val, k);
        ln("store %s %s, ptr %s", kind_ty(k), val.s, ptr.s);
    }
}

// 添え字の正規化と検査。許可範囲は -len..len-1。idx は正規化済みの添え字（i64）を返す
static V index_checked(Node* node, V arr, V idx) {
    if (node->idx_trusted || unchecked_index) {
        return idx;
    }
    long c;
    bool nonneg = (v_is_const(idx, &c) && c >= 0) || nonneg_proven(node);
    if (nonneg && node->idx_normalize_only) {
        return idx; // 補正も検査も不要
    }
    V len = array_len(arr);
    V norm = idx;
    if (!nonneg) {
        V neg = tmp('b');
        ln("%s = icmp slt i64 %s, 0", neg.s, idx.s);
        V sum = tmp('i');
        ln("%s = add i64 %s, %s", sum.s, idx.s, len.s);
        norm = tmp('i');
        ln("%s = select i1 %s, i64 %s, i64 %s", norm.s, neg.s, sum.s, idx.s);
    }
    if (node->idx_normalize_only) {
        return norm;
    }
    V ok = tmp('b');
    ln("%s = icmp ult i64 %s, %s", ok.s, norm.s, len.s);
    int good = new_id(), bad = new_id();
    term("br i1 %s, label %%L%d, label %%L%d", ok.s, good, bad);
    emit_label(bad);
    if (debug_checks) {
        debug_error(node->tok, SPELL_ERR_INDEX);
    } else {
        rt_noreturn("spell_index_error");
    }
    emit_label(good);
    return norm;
}

// 配列要素のアドレス
static V index_addr(Node* node, V* arr_out) {
    Node* base = node->left_child;
    V arr = as_p(gen_expr(base));
    V idx = as_i(gen_expr(node->right_child));
    idx = index_checked(node, arr, idx);
    int es = elem_stride(index_array_type(node));
    V off = idx;
    if (es != 1) {
        off = tmp('i');
        ln("%s = mul nsw i64 %s, %d", off.s, idx.s, es);
    }
    V p = tmp('p');
    ln("%s = getelementptr inbounds i8, ptr %s, i64 %s", p.s, arr.s, off.s);
    if (arr_out) {
        *arr_out = arr;
    }
    return p;
}

static bool index_may_cache(Node* node) {
    if (!layout_rangesum_cache_active() || !node || node->kind != ND_INDEX) {
        return false;
    }
    TypeKind elem = index_array_type(node)->elem->kind;
    return elem == TY_INT || elem == TY_UNKNOWN || elem == TY_VAR;
}

// ---- 箱に入れない value class ----

static bool member_unboxed(Node* n) {
    Node* owner = n->left_child;
    return owner->type ? unbox_type(owner->type) : unbox_class_words(n->klass) != 0;
}

// offset のフィールドの語を取り出す。float はビット列のまま渡す
static V value_field(V value, int offset, char want) {
    if (value.t == '2') {
        V word = tmp('1');
        ln("%s = extractvalue { i64, i64 } %s, %d", word.s, value.s, offset / layout_word_bytes());
        value = word;
    }
    value = coerce(value, '1');
    if (want == 'd') {
        V r = tmp('d');
        ln("%s = bitcast i64 %s to double", r.s, value.s);
        return r;
    }
    value.t = want;
    return value;
}

// ---- 場所（左辺値） ----

static V gvar_ptr(Node* n, char* kind) {
    int id = gvar_id(n);
    *kind = gv_table[id].kind;
    V v = {.t = 'p'};
    snprintf(v.s, sizeof(v.s), "@g%d", id);
    return v;
}

static V gen_place(Node* n, char* kind) {
    switch (n->kind) {
        case ND_LVAR: {
            if (is_rw_param(n)) {
                V sp = slot_ptr(n->offset, 'p');
                V p = tmp('p');
                ln("%s = load ptr, ptr %s", p.s, sp.s);
                *kind = llkind(n->type);
                return p;
            }
            char declared = llkind(n->type);
            Slot* s = get_slot(n->offset, declared);
            s->wide |= declared == '2';
            *kind = is_value_kind(declared) || is_value_kind(s->kind) ? declared : s->kind;
            // 型の無い参照（ループの書き戻し・多重代入の退避）は、直近の幅で読む
            if (!untyped(n->type)) {
                s->holds_wide = declared == '2';
            } else if (s->holds_wide) {
                *kind = '2';
            }
            return slot_ptr(n->offset, s->kind);
        }
        case ND_GVAR:
            return gvar_ptr(n, kind);
        case ND_CAPVAR: {
            Capture* capture = find_capture(n->offset);
            *kind = llkind(n->type);
            return capture_place(capture);
        }
        case ND_INDEX: {
            V p = index_addr(n, NULL);
            *kind = llkind(index_array_type(n)->elem);
            return p;
        }
        case ND_MEMBER: {
            if (n->func) {
                unsupported("プロパティの代入");
            }
            *kind = llkind(n->type);
            if (member_unboxed(n)) {
                // 値で持つクラスのフィールドへの書き込みは __init__ の self のみ。
                char owner_kind;
                return byte_addr(gen_place(n->left_child, &owner_kind), n->offset);
            }
            V base = as_p(gen_expr(n->left_child));
            V p = tmp('p');
            ln("%s = getelementptr inbounds i8, ptr %s, i64 %d", p.s, base.s, n->offset);
            Field* field = member_field(n);
            return slot_value(p, field ? field->type : n->type);
        }
        case ND_TINDEX: {
            *kind = llkind(n->type);
            V p = byte_addr(gen_expr(n->left_child), layout_tuple_component_offset((int)n->val));
            Type* tuple = n->left_child->type;
            return slot_value(p, tuple && tuple->kind == TY_TUPLE ? tuple->elems[n->val] : n->type);
        }
        case ND_UNARY:
            if (n->op.unop == OP_DEREF) {
                *kind = llkind(n->type);
                return as_p(gen_expr(n->left_child));
            }
            break;
        default:
            break;
    }
    unsupported("代入先の形式（ノード種別 %d）", (int)n->kind);
    return v_null();
}

static V load_place(V ptr, char kind) {
    V r = tmp(kind);
    ln("%s = load %s, ptr %s", r.s, kind_ty(kind), ptr.s);
    return r;
}

// ---- 算術 ----

static V binop_plain(const char* op, V a, V b) {
    V r = tmp('i');
    ln("%s = %s i64 %s, %s", r.s, op, as_i(a).s, as_i(b).s);
    return r;
}

// debug の除算は 0 除算を位置つきで止め、int の最小値 / -1 は現行の idiv と同じく SIGFPE にする
static void check_divisor(Node* node, V a, V b) {
    long c;
    bool known = v_is_const(b, &c);
    if (!known || c == 0) {
        V zero = tmp('b');
        ln("%s = icmp eq i64 %s, 0", zero.s, b.s);
        fail_if(zero, node, SPELL_ERR_DIV_ZERO, NULL);
    }
    if (!known || c == -1) {
        V negative = tmp('b'), minimum = tmp('b'), overflow = tmp('b');
        ln("%s = icmp eq i64 %s, -1", negative.s, b.s);
        ln("%s = icmp eq i64 %s, -9223372036854775808", minimum.s, a.s);
        ln("%s = and i1 %s, %s", overflow.s, negative.s, minimum.s);
        int bad = new_id(), good = new_id();
        term("br i1 %s, label %%L%d, label %%L%d", overflow.s, bad, good);
        emit_label(bad);
        rt_noreturn("spell_fpe_error");
        emit_label(good);
    }
}

static V floor_divmod(bool is_mod, V a, V b, Node* node) {
    a = as_i(a);
    b = as_i(b);
    long c;
    bool have_const = v_is_const(b, &c);
    if (debug_checks) {
        check_divisor(node, a, b);
    }
    V q = tmp('i'), r = tmp('i');
    ln("%s = sdiv i64 %s, %s", q.s, a.s, b.s);
    ln("%s = srem i64 %s, %s", r.s, a.s, b.s);
    V adj = tmp('b');
    if (have_const && c > 0) {
        ln("%s = icmp slt i64 %s, 0", adj.s, r.s);
    } else if (have_const && c < 0) {
        ln("%s = icmp sgt i64 %s, 0", adj.s, r.s);
    } else {
        V nz = tmp('b'), x = tmp('i'), ng = tmp('b');
        ln("%s = icmp ne i64 %s, 0", nz.s, r.s);
        ln("%s = xor i64 %s, %s", x.s, r.s, b.s);
        ln("%s = icmp slt i64 %s, 0", ng.s, x.s);
        ln("%s = and i1 %s, %s", adj.s, nz.s, ng.s);
    }
    V res = tmp('i');
    if (is_mod) {
        V plus = tmp('i');
        ln("%s = add i64 %s, %s", plus.s, r.s, b.s);
        ln("%s = select i1 %s, i64 %s, i64 %s", res.s, adj.s, plus.s, r.s);
    } else {
        V minus = tmp('i');
        ln("%s = sub i64 %s, 1", minus.s, q.s);
        ln("%s = select i1 %s, i64 %s, i64 %s", res.s, adj.s, minus.s, q.s);
    }
    return res;
}

// シフト: 量が負なら実行時エラー、64 以上なら左は 0・右は符号拡張
static V shift_op(bool left, V a, V amt, Node* node) {
    a = as_i(a);
    amt = as_i(amt);
    long c;
    if (v_is_const(amt, &c)) {
        if (c >= 64) {
            if (left) {
                return v_const(0);
            }
            V r = tmp('i');
            ln("%s = ashr i64 %s, 63", r.s, a.s);
            return r;
        }
        if (c <= 0) {
            return a;
        }
        V r = tmp('i');
        ln("%s = %s i64 %s, %ld", r.s, left ? "shl" : "ashr", a.s, c);
        return r;
    }
    V neg = tmp('b');
    ln("%s = icmp slt i64 %s, 0", neg.s, amt.s);
    fail_if(neg, node, SPELL_ERR_SHIFT, "spell_shift_error");
    V big = tmp('b');
    ln("%s = icmp ugt i64 %s, 63", big.s, amt.s);
    V res = tmp('i');
    if (left) {
        V masked = tmp('i'), sh = tmp('i');
        ln("%s = and i64 %s, 63", masked.s, amt.s);
        ln("%s = shl i64 %s, %s", sh.s, a.s, masked.s);
        ln("%s = select i1 %s, i64 0, i64 %s", res.s, big.s, sh.s);
    } else {
        V clamped = tmp('i');
        ln("%s = select i1 %s, i64 63, i64 %s", clamped.s, big.s, amt.s);
        ln("%s = ashr i64 %s, %s", res.s, a.s, clamped.s);
    }
    return res;
}

static V compare(const char* pred, V a, V b) {
    V r = tmp('b');
    if (a.t == 'p' && b.t == 'p') {
        ln("%s = icmp %s ptr %s, %s", r.s, pred, a.s, b.s);
    } else {
        ln("%s = icmp %s i64 %s, %s", r.s, pred, as_i(a).s, as_i(b).s);
    }
    return r;
}

// && と ||（短絡）。結果は i1
static V logical(bool is_and, Node* node) {
    V l = as_b(gen_cond(node->left_child));
    int lhs_end = cur_label;
    int rhs = new_id(), done = new_id();
    if (is_and) {
        term("br i1 %s, label %%L%d, label %%L%d", l.s, rhs, done);
    } else {
        term("br i1 %s, label %%L%d, label %%L%d", l.s, done, rhs);
    }
    emit_label(rhs);
    V r = as_b(gen_cond(node->right_child));
    int rhs_end = cur_label;
    br(done);
    emit_label(done);
    V res = tmp('b');
    ln("%s = phi i1 [ %s, %%L%d ], [ %s, %%L%d ]", res.s, is_and ? "false" : "true", lhs_end,
        r.s, rhs_end);
    return res;
}

// 提出モードは nsw（溢れは未定義）。debug は溢れを位置つきで止める
static V checked_arith(Node* node, const char* op, V a, V b) {
    if (!debug_checks) {
        char plain[16];
        snprintf(plain, sizeof(plain), "%s nsw", op);
        return binop_plain(plain, a, b);
    }
    a = as_i(a);
    b = as_i(b);
    V pair = tmp('i'), r = tmp('i'), overflow = tmp('b');
    ln("%s = call { i64, i1 } @llvm.s%s.with.overflow.i64(i64 %s, i64 %s)", pair.s, op, a.s, b.s);
    ln("%s = extractvalue { i64, i1 } %s, 0", r.s, pair.s);
    ln("%s = extractvalue { i64, i1 } %s, 1", overflow.s, pair.s);
    fail_if(overflow, node, SPELL_ERR_OVERFLOW, NULL);
    return r;
}

static V gen_binop(Node* node) {
    BinOp op = node->op.binop;
    if (op == OP_AND || op == OP_OR) {
        return logical(op == OP_AND, node);
    }
    V a = gen_expr(node->left_child);
    V b = gen_expr(node->right_child);
    switch (op) {
        case OP_ADD: return checked_arith(node, "add", a, b);
        case OP_SUB: return checked_arith(node, "sub", a, b);
        case OP_MUL: return checked_arith(node, "mul", a, b);
        case OP_WADD: return binop_plain("add", a, b);
        case OP_WSUB: return binop_plain("sub", a, b);
        case OP_WMUL: return binop_plain("mul", a, b);
        case OP_BITAND: return binop_plain("and", a, b);
        case OP_BITOR: return binop_plain("or", a, b);
        case OP_BITXOR: return binop_plain("xor", a, b);
        case OP_DIV: return floor_divmod(false, a, b, node);
        case OP_MOD: return floor_divmod(true, a, b, node);
        case OP_SHL: return shift_op(true, a, b, node);
        case OP_SHR: return shift_op(false, a, b, node);
        case OP_EQ: return compare("eq", a, b);
        case OP_NE: return compare("ne", a, b);
        case OP_LT: return compare("slt", a, b);
        case OP_LE: return compare("sle", a, b);
        default:
            break;
    }
    unsupported("二項演算 %d", (int)op);
    return v_const(0);
}

static V gen_flop(Node* node) {
    V a = coerce(gen_expr(node->left_child), 'd');
    V b = coerce(gen_expr(node->right_child), 'd');
    const char* op;
    char kind = 'd';
    switch (node->op.binop) {
        case OP_ADD: op = "fadd"; break;
        case OP_SUB: op = "fsub"; break;
        case OP_MUL: op = "fmul"; break;
        case OP_DIV: op = "fdiv"; break;
        case OP_EQ: op = "fcmp oeq"; kind = 'b'; break;
        case OP_NE: op = "fcmp une"; kind = 'b'; break;
        case OP_LT: op = "fcmp olt"; kind = 'b'; break;
        case OP_LE: op = "fcmp ole"; kind = 'b'; break;
        default: unsupported("float の演算 %d", node->op.binop); return v_const(0);
    }
    V result = tmp(kind);
    ln("%s = %s double %s, %s", result.s, op, a.s, b.s);
    return result;
}

static V gen_satop(Node* node) {
    V a = gen_expr(node->left_child);
    V b = gen_expr(node->right_child);
    const char* name = NULL;
    SpellInfOp op = SPELL_INF_ADD;
    switch (node->op.binop) {
        case OP_ADD: name = "spell_inf_add"; op = SPELL_INF_ADD; break;
        case OP_SUB: name = "spell_inf_sub"; op = SPELL_INF_SUB; break;
        case OP_MUL: name = "spell_inf_mul"; op = SPELL_INF_MUL; break;
        case OP_DIV: name = "spell_inf_div"; op = SPELL_INF_DIV; break;
        case OP_MOD: name = "spell_inf_mod"; op = SPELL_INF_MOD; break;
        default: unsupported("inf の演算 %d", (int)node->op.binop);
    }
    if (debug_checks) {
        V file = site_file();
        rt_call('v', "spell_inf_check", "iiipii", v_const(op), a, b, file,
            v_const(token_line(node->tok)), v_const(cur_fn->from_prelude));
    }
    return rt_call('i', name, "ii", a, b);
}

// ---- 呼び出し ----

typedef struct {
    const char* c_name;
    char ret;       // 'v' / 'i' / 'p'
    const char* args;
} BuiltinInfo;

static const BuiltinInfo* builtin_info(int b) {
    static const BuiltinInfo builtins[] = {
        [BUILTIN_PRINT_INT] = {"spell_print_int", 'i', "i"},
        [BUILTIN_PRINT_INT_NONL] = {"spell_print_int_nonl", 'i', "i"},
        [BUILTIN_PRINT_STR] = {"spell_print_str", 'i', "p"},
        [BUILTIN_INT_TO_STR] = {"spell_int_to_str", 'p', "i"},
        [BUILTIN_READ_STDIN_CHARS] = {"spell_read_stdin_chars", 'p', ""},
        [BUILTIN_STDERR_CHARS] = {"spell_stderr_chars", 'i', "p"},
        [BUILTIN_ARGC] = {"spell_argc", 'i', ""},
        [BUILTIN_ARGV_CHARS] = {"spell_argv_chars", 'p', "i"},
        [BUILTIN_READ_FILE_CHARS] = {"spell_read_file_chars", 'p', "p"},
        [BUILTIN_WRITE_FILE_CHARS] = {"spell_write_file_chars", 'i', "pp"},
        [BUILTIN_STDIN_CHAR] = {"spell_getchar", 'i', ""},
        [BUILTIN_EXIT] = {"spell_exit", 'v', "i"},
        [BUILTIN_FLOAT_TO_STR] = {"spell_float_to_str", 'p', "d"},
        [BUILTIN_STR_TO_FLOAT] = {"spell_str_to_float", 'd', "p"},
        [BUILTIN_CHAR_ARRAY_EQ] = {"spell_char_array_eq", 'i', "pp"},
        [BUILTIN_INT_ARRAY_MUL] = {"spell_int_array_repeat", 'p', "pi"},
        [BUILTIN_INT_ARRAY_SLICE] = {"spell_int_array_slice", 'p', "pii"},
        [BUILTIN_INT_ARRAY_EQ] = {"spell_int_array_eq", 'i', "pp"},
        [BUILTIN_INT_ARRAY_LT] = {"spell_int_array_lt", 'i', "pp"},
        [BUILTIN_INT_ARRAY_COUNT] = {"spell_int_array_count", 'i', "pi"},
        [BUILTIN_INT_ARRAY_CONTAINS] = {"spell_int_array_contains", 'i', "pi"},
        [BUILTIN_INT_ARRAY_SUM] = {"spell_int_array_sum", 'i', "p"},
        [BUILTIN_INT_ARRAY_MIN] = {"spell_int_array_min", 'i', "pi"},
        [BUILTIN_INT_ARRAY_MAX] = {"spell_int_array_max", 'i', "pi"},
        [BUILTIN_INT_ARRAY_REV] = {"spell_int_array_rev", 'p', "p"},
        [BUILTIN_INT_ARRAY_ADD] = {"spell_int_array_add", 'p', "pp"},
        [BUILTIN_INT_ARRAY_HASH] = {"spell_int_array_hash", 'i', "p"},
        [BUILTIN_STR_SLICE] = {"spell_str_slice", 'p', "pii"},
        [BUILTIN_STR_ADD] = {"spell_str_add", 'p', "pp"},
        [BUILTIN_STR_JOIN] = {"spell_str_join", 'p', "pp"},
        [BUILTIN_STR_LT] = {"spell_str_lt", 'i', "pp"},
        [BUILTIN_STR_STARTS_WITH] = {"spell_str_starts_with", 'i', "pp"},
        [BUILTIN_STR_ENDS_WITH] = {"spell_str_ends_with", 'i', "pp"},
        [BUILTIN_STR_FIND] = {"spell_str_find", 'i', "pp"},
        [BUILTIN_STR_COUNT] = {"spell_str_count", 'i', "pp"},
        [BUILTIN_STR_REPLACE] = {"spell_str_replace", 'p', "ppp"},
        [BUILTIN_STR_MUL] = {"spell_str_mul", 'p', "pi"},
        [BUILTIN_STR_LOWER] = {"spell_str_lower", 'p', "p"},
        [BUILTIN_STR_UPPER] = {"spell_str_upper", 'p', "p"},
        [BUILTIN_STR_STRIP] = {"spell_str_strip", 'p', "p"},
        [BUILTIN_STR_REV] = {"spell_str_rev", 'p', "p"},
        [BUILTIN_STR_TO_INT] = {"spell_str_to_int", 'i', "p"},
        [BUILTIN_STR_HASH] = {"spell_str_hash", 'i', "p"},
        [BUILTIN_STR_OWN] = {"spell_str_own", 'p', "p"},
        [BUILTIN_STR_WRITEBACK] = {"spell_str_writeback", 'p', "ppii"},
        [BUILTIN_STR_PIN] = {"spell_str_pin", 'v', "p"},
        [BUILTIN_STR_APPEND] = {"spell_str_append", 'p', "pp"},
        [BUILTIN_WIDEN_INT_ARRAY] = {"spell_widen_array", 'p', "p"},
        [BUILTIN_HASH_SEED] = {"spell_hash_seed", 'i', ""},
    };
    if (b > 0 && (size_t)b < sizeof(builtins) / sizeof(builtins[0]) && builtins[b].c_name) {
        return &builtins[b];
    }
    return NULL;
}

// 配列の並びを作業領域に並べて、ランタイムで1回の確保にまとめて連結する
static V gen_array_concat(Node* node) {
    int count = 0;
    for (Node* a = node->args; a; a = a->next) {
        count++;
    }
    V* values = malloc((size_t)count * sizeof(*values));
    int i = 0;
    for (Node* a = node->args; a; a = a->next) {
        values[i++] = gen_expr(a);
    }
    V parts = stack_record(count * layout_word_bytes());
    for (i = 0; i < count; i++) {
        V slot = tmp('p');
        ln("%s = getelementptr inbounds ptr, ptr %s, i64 %d", slot.s, parts.s, i);
        store_place(slot, 'p', values[i]);
    }
    free(values);
    emit_location(node->tok);
    return rt_call('p', "spell_array_concat", "pii", parts, v_const(count),
        v_const(elem_stride(node->type)));
}

static V gen_builtin_call(Node* node, Node* receiver, Node* args) {
    int builtin = node->builtin;
    if (builtin == BUILTIN_ARRAY_CONCAT) {
        return gen_array_concat(node);
    }
    if (builtin == BUILTIN_ARRAY_SHRINK || builtin == BUILTIN_STR_ARRAY_SHRINK) {
        Node* array = receiver ? receiver : args;
        Type* elem = elem_supported(array->type) ? array->type->elem : NULL;
        V value = gen_expr(array);
        V drop = can_drop(elem) && !is_inline_tuple(elem) ? value_helper(elem, true) : v_null();
        emit_location(node->tok);
        return rt_call('i', "spell_array_shrink", "pp", value, drop);
    }
    const BuiltinInfo* bi = builtin_info(builtin);
    if (!bi) {
        unsupported("組み込みプリミティブ（%d）", builtin);
    }
    V values[4];
    size_t count = 0;
    if (receiver) {
        values[count++] = gen_expr(receiver);
    }
    for (Node* a = args; a; a = a->next) {
        if (count == sizeof(values) / sizeof(values[0])) {
            unsupported("組み込みプリミティブの引数");
        }
        values[count++] = gen_expr(a);
    }
    if (count != strlen(bi->args)) {
        unsupported("組み込みプリミティブの引数");
    }
    emit_location(node->tok);
    switch (count) {
        case 0: return rt_call(bi->ret, bi->c_name, "");
        case 1: return rt_call(bi->ret, bi->c_name, bi->args, values[0]);
        case 2: return rt_call(bi->ret, bi->c_name, bi->args, values[0], values[1]);
        case 3: return rt_call(bi->ret, bi->c_name, bi->args, values[0], values[1], values[2]);
        case 4: return rt_call(bi->ret, bi->c_name, bi->args, values[0], values[1], values[2], values[3]);
    }
    unsupported("組み込みプリミティブの引数");
    return v_const(0);
}

static bool inline_return(Function* fn) {
    return is_inline_tuple(fn->return_type) && !fn->ret_boundary_box;
}

static V emit_call(const char* name, V* args, const char* kinds, int nargs,
        char ret, Type* tuple_ret, bool boxed, const V* closure) {
    Buf operands = {0};
    V result = v_const(0);
    if (tuple_ret) {
        result = boxed ? heap_tuple(tuple_ret, TUPLE_ALLOC_BOUNDARY_BOX)
                       : stack_record(layout_tuple_record_bytes(tuple_ret));
        buf_printf(&operands, "ptr %s", result.s);
    }
    for (int i = 0; i < nargs; i++) {
        V arg = coerce(args[i], kinds[i]);
        buf_printf(&operands, "%s%s %s", operands.n ? ", " : "", kind_ty(kinds[i]), arg.s);
    }
    if (closure) {
        buf_printf(&operands, "%sptr %s", operands.n ? ", " : "", closure->s);
    }
    const char* text = operands.p ? operands.p : "";
    if (ret == 'v' || tuple_ret) {
        ln("call void %s(%s)", name, text);
    } else {
        result = tmp(ret);
        ln("%s = call %s %s(%s)", result.s, kind_ty(ret), name, text);
    }
    free(operands.p);
    return result;
}

static V call_function(Node* call, Function* fn, V* args, int nargs) {
    char name[40], kinds[MAX_PARAMS];
    snprintf(name, sizeof(name), "@f%d", fn_id(fn));
    prelude_called_directly |= is_prelude_init(fn);
    for (int i = 0; i < nargs; i++) {
        kinds[i] = param_kind(fn, i);
    }
    Type* tuple_ret = inline_return(fn) ? fn->return_type : NULL;
    V env = v_null();
    if (call) {
        emit_location(call->tok);
    }
    return emit_call(name, args, kinds, nargs, ret_kind(fn), tuple_ret,
        call && !call->temp_offset, fn->is_lambda ? &env : NULL);
}

// 関数値のコードポインタ。通常の関数はアダプタ @invoke で呼ぶ
static V function_code(Function* fn) {
    V code = {.t = 'p'};
    snprintf(code.s, sizeof(code.s), fn->is_lambda ? "@f%d" : "@invoke%d", fn_id(fn));
    return code;
}

// 捕捉の無い関数値は定数にする。通常の関数はアダプタの出力も要る
static void use_static_closure(Function* fn) {
    int id = fn_id(fn);
    if (!fn_table[id].as_value) {
        fn_table[id].as_value = true;
        V code = function_code(fn);
        buf_printf(&out_globals, "@closure%d = private constant ptr %s\n", id, code.s);
    }
}

// 値で捕捉した 2 語の値は、環境の末尾に実体を置く
static bool capture_wide(Capture* c) { return !c->by_ref && is_wide(c->type); }

// until の実体の位置。until が NULL なら環境全体の大きさ
static int closure_wide_offset(Node* lambda, const Capture* until) {
    int bytes = layout_word_bytes();
    for (Capture* c = lambda->captures; c; c = c->next) {
        int size = layout_word_bytes() + c->env_byte_offset + layout_capture_bytes(c->type);
        if (size > bytes) bytes = size;
    }
    for (Capture* c = lambda->captures; c && c != until; c = c->next) {
        if (capture_wide(c)) bytes += wide_bytes();
    }
    return bytes;
}

static int closure_record_bytes(Node* lambda) {
    return closure_wide_offset(lambda, NULL);
}

// 環境が自分で持つ複製を作る捕捉
static bool capture_owns_copy(Capture* c) {
    return !c->by_ref && !c->borrowed && !capture_tuple_inline(c) && can_drop(c->type);
}

// 呼び出しを終えた引数のラムダについて、捕捉の複製と環境を解放する。
// values は args の各引数の値
static void release_closure_args(Node* args, V* values) {
    int i = 0;
    for (Node* a = args; a; a = a->next, i++) {
        if (a->kind != ND_LAMBDA || !a->captures || !a->closure_release) {
            continue;
        }
        V closure = values[i];
        bool inline_env = false;
        for (Capture* c = a->captures; c; c = c->next) {
            inline_env |= capture_tuple_inline(c);
            if (capture_owns_copy(c)) {
                V slot = byte_addr(closure, layout_word_bytes() + c->env_byte_offset);
                drop_value(load_place(slot, llkind(c->type)), c->type);
            }
        }
        if (!a->closure_on_stack && !inline_env) {
            rt_call('v', "spell_inst_free", "pi", closure, v_const(closure_record_bytes(a)));
        }
    }
}

static V gen_function_value(Node* node) {
    Function* fn = node->func;
    if (!fn) {
        unsupported("関数参照 %.*s", node->len, node->name);
    }
    int id = fn_id(fn);
    V code = function_code(fn);
    if (!node->captures) {
        use_static_closure(fn);
        V closure = {.t = 'p'};
        snprintf(closure.s, sizeof(closure.s), "@closure%d", id);
        return closure;
    }
    int bytes = closure_record_bytes(node);
    V closure = node->closure_on_stack ? stack_record(bytes) : inst_record(bytes);
    store_place(closure, 'p', code);
    for (Capture* c = node->captures; c; c = c->next) {
        char kind = llkind(c->type);
        V dest = byte_addr(closure, layout_word_bytes() + c->env_byte_offset);
        V src;
        Capture* parent = c->src_is_env ? find_capture(c->src_offset) : NULL;
        if (c->src_cap) parent = c->src_cap;
        bool inline_src = capture_tuple_inline(parent);
        if (c->src_is_env) {
            src = capture_place(parent);
        } else {
            Node local = {.kind = ND_LVAR, .offset = c->src_offset, .type = c->type};
            src = gen_place(&local, &kind);
        }
        if (c->by_ref) {
            store_place(dest, 'p', src);
            continue;
        }
        V value = inline_src ? src : load_place(src, kind);
        if (capture_wide(c)) {
            V data = byte_addr(closure, closure_wide_offset(node, c));
            store_place(dest, 'p', data);
            dest = data;
        }
        if (capture_tuple_inline(c)) {
            record_move(dest, value, layout_tuple_record_bytes(c->type));
        } else {
            if (capture_owns_copy(c)) {
                value = copy_value_as(value, c->type, TUPLE_ALLOC_CAPTURE_COPY);
            }
            store_place(dest, kind, value);
        }
    }
    for (GenClear* clear = node->gen_clears; clear; clear = clear->next) {
        if (closure_capture_escapes(node, clear->capture)) {
            clear_place(flag_place(clear->flag_off), 'i');
        }
    }
    return closure;
}

// この関数で書き換えない関数型の引数なら、その番号。そうでなければ -1
static int stable_fn_param(Node* n) {
    if (n->kind != ND_LVAR) {
        return -1;
    }
    for (int i = 0; i < cur_fn->nparams && i < MAX_PARAMS; i++) {
        if ((cur_fn->llvm_stable_fn_params >> i & 1) && layout_param_offset(i) == n->offset) {
            return i;
        }
    }
    return -1;
}

static V vcall_code(Node* node, V closure) {
    if (node->devirt_target) {
        if (!node->devirt_target->is_lambda) {
            use_static_closure(node->devirt_target);
        }
        return function_code(node->devirt_target);
    }
    int p = stable_fn_param(node->left_child);
    if (p >= 0) {
        V code = {.t = 'p'};
        snprintf(code.s, sizeof(code.s), "%%code%d", p);
        return code;
    }
    return load_place(closure, 'p');
}

static V gen_vcall(Node* node) {
    V closure = node->vcall_target ? v_null() : gen_expr(node->left_child);
    Type* type = node->left_child->type;
    V args[MAX_PARAMS];
    char kinds[MAX_PARAMS];
    int n = 0;
    for (Node* a = node->args; a; a = a->next) {
        if (n == MAX_PARAMS) {
            unsupported("引数が多すぎます");
        }
        args[n] = gen_expr(a);
        if (a->kind == ND_UNARY && a->op.unop == OP_ADDR && a->borrow_addr) {
            kinds[n] = 'p';
        } else if (type && type->kind == TY_FUNC) {
            kinds[n] = llkind(type->func_params[n]);
        } else {
            kinds[n] = args[n].t == 'b' ? 'i' : args[n].t;
        }
        n++;
    }
    if (node->vcall_target) {
        return call_function(node, node->vcall_target, args, n);
    }
    V code = vcall_code(node, closure);
    Type* ret = type && type->kind == TY_FUNC ? type->func_ret : node->type;
    emit_location(node->tok);
    return emit_call(code.s, args, kinds, n, is_unit(ret) ? 'v' : llkind(ret),
        is_inline_tuple(ret) ? ret : NULL, !node->temp_offset, &closure);
}

static void str_literal(int id) {
    if (!lit_done) {
        lit_done = calloc((size_t)str_lit_total() + 1, sizeof(bool));
    }
    if (lit_done[id]) {
        return;
    }
    lit_done[id] = true;
    char* bytes;
    int len;
    str_lit_get(id, &bytes, &len);
    const char* cache_type = layout_rangesum_cache_active() ? "i64, " : "";
    const char* cache_value = layout_rangesum_cache_active() ? "i64 0, " : "";
    buf_printf(&out_globals, "@lit%dc = private global { %si64, i64, [%d x i8] } { %si64 %d, i64 %d, [%d x i8] c\"",
        id, cache_type, len, cache_value, len, len, len);
    for (int i = 0; i < len; i++) {
        buf_printf(&out_globals, "\\%02X", (unsigned char)bytes[i]);
    }
    buf_printf(&out_globals, "\" }, align 8\n");
    buf_printf(&out_globals,
        "@lit%d = private global { ptr, i64 } { ptr getelementptr inbounds (i8, ptr @lit%dc, i64 %d), i64 %ld }, align 8\n",
        id, id, layout_array_header_bytes(), STR_COUNT_IMMORTAL);
}

static V gen_construct(Node* node) {
    V args[MAX_PARAMS];
    int n = 1;
    for (Node* a = node->args; a; a = a->next) {
        if (n == MAX_PARAMS) {
            unsupported("引数が多すぎます");
        }
        args[n++] = gen_expr(a);
    }
    int bytes = instance_bytes(node->type, node->klass);
    bool unboxed = unbox_type(node->type);
    char kind = llkind(node->type);
    if (unboxed) {
        if (!node->func) {
            return v_zero(kind);
        }
        args[0] = stack_record(unbox_words(node->type) * layout_word_bytes());
        clear_place(args[0], kind);
    } else if (is_str_type(node->type)) {
        args[0] = rt_call('p', "spell_str_alloc", "p", v_null());
    } else if (node->view_off) {
        args[0] = stack_record(bytes);
        rt_call('v', "spell_record_zero", "pi", args[0], v_const(bytes));
    } else {
        args[0] = inst_record(bytes);
    }
    if (!unboxed && !is_str_type(node->type)) {
        for (Field* field = node->klass->fields; field; field = field->next) {
            if (is_wide(field->type)) {
                store_place(byte_addr(args[0], field->offset), 'p',
                    byte_addr(args[0], field_wide_offset(node->klass, field)));
            }
        }
    }
    if (node->func) {
        emit_location(node->tok);
        call_function(NULL, node->func, args, n);
        release_closure_args(node->args, args + 1);
    }
    return unboxed ? load_place(args[0], kind) : args[0];
}

static V gen_funcall(Node* node) {
    if (node->debug_call) {
        return v_const(0); // submit では debug() は引数ごと消える
    }
    if (node->lit_id > 0) {
        str_literal(node->lit_id);
        V v = {.t = 'p'};
        snprintf(v.s, sizeof(v.s), "@lit%d", node->lit_id);
        return v;
    }
    if (node->klass) {
        return gen_construct(node);
    }
    if (node->builtin) {
        return gen_builtin_call(node, NULL, node->args);
    }
    Function* fn = node->func;
    if (!fn) fn = find_plain_function(prog_head, node->name, node->len);
    V args[MAX_PARAMS];
    int n = 0;
    for (Node* a = node->args; a; a = a->next) {
        if (n == MAX_PARAMS) {
            unsupported("引数が多すぎます");
        }
        args[n++] = gen_expr(a);
    }
    if (fn) {
        V result = call_function(node, fn, args, n);
        release_closure_args(node->args, args);
        return result;
    }
    const ExternInfo* external = find_spell_extern(node->name, node->len);
    if (!external || n != external->nparams) {
        unsupported("外部関数 %.*s の呼び出し", node->len, node->name);
    }
    char symbol[64];
    snprintf(symbol, sizeof(symbol), "@%s", external->name);
    emit_location(node->tok);
    V result = emit_call(symbol, args, external->abi_params, n, external->abi_ret, NULL, false, NULL);
    return coerce(result, llkind(external->ret));
}

static V gen_fstr(Node* node) {
    int count = node->fstr_parts;
    Node** parts = malloc(sizeof(*parts) * (size_t)count);
    Node* chain = node;
    for (int i = count - 1; i > 0; i--) {
        parts[i] = chain->args;
        chain = chain->left_child;
    }
    parts[0] = chain;
    V buffer = stack_record(count * (int)sizeof(FstrPart));
    for (int i = 0; i < count; i++) {
        Node* part = parts[i];
        FstrKind kind = part->lit_id > 0 ? FSTR_LITERAL
            : part->builtin == BUILTIN_FLOAT_TO_STR ? FSTR_OWNED_STR : FSTR_INTEGER;
        V value = gen_expr(kind == FSTR_INTEGER ? part->left_child : part);
        V dest = byte_addr(buffer, i * (int)sizeof(FstrPart));
        store_place(dest, 'i', value);
        store_place(byte_addr(dest, layout_word_bytes()), 'i', v_const(kind));
    }
    free(parts);
    str_literal(zero_lit);
    V zero = {.t = 'p'};
    snprintf(zero.s, sizeof(zero.s), "@lit%d", zero_lit);
    return rt_call('p', "spell_fstr", "pip", buffer, v_const(count), zero);
}

// `s[i] == "a"` の形は文字表を経由せず、1 バイトを直接比べる。
static V gen_char_compare(Node* get, unsigned char byte, const char* setcc, Field* field) {
    V str = as_p(gen_expr(get->left_child));
    V idx = as_i(gen_expr(get->args));
    V chars = load_place(byte_addr(str, field->offset), 'p');
    idx = index_checked(get, chars, idx);
    V addr = tmp('p'), c = tmp('i'), result = tmp('b');
    ln("%s = getelementptr inbounds i8, ptr %s, i64 %s", addr.s, chars.s, idx.s);
    ln("%s = load i8, ptr %s", c.s, addr.s);
    const char* pred = !strcmp(setcc, "sete") ? "eq" : !strcmp(setcc, "setne") ? "ne"
        : !strcmp(setcc, "seta") ? "ugt" : !strcmp(setcc, "setb") ? "ult"
        : !strcmp(setcc, "setae") ? "uge" : "ule";
    ln("%s = icmp %s i8 %s, %d", result.s, pred, c.s, (int)(signed char)byte);
    return result;
}

// 受け手の実体の解放を、呼び出しから抜けるまで延ばす
static bool pins_receiver(Node* node) {
    return node->pin_receiver && !unbox_type(node->func->klass->type);
}

static void pin_receiver_record(Node* node, V receiver) {
    if (node->func->param_borrow[0] == BORROW_RW) {
        receiver = load_place(receiver, 'p');
    }
    rt_call('v', "spell_pin_push", "p", receiver);
}

static void unpin_receiver_record(Node* node) {
    V dropped = rt_call('p', "spell_pin_pop", "");
    drop_value(dropped, node->func->klass->type);
}

static V gen_mcall(Node* node) {
    if (node->fstr_parts) {
        return gen_fstr(node);
    }
    unsigned char byte;
    const char* setcc;
    Field* chars;
    Node* get = str_char_compare_fusion(node, &byte, &setcc, &chars);
    if (get) {
        return gen_char_compare(get, byte, setcc, chars);
    }
    if (node->builtin) {
        return gen_builtin_call(node, node->left_child, node->args);
    }
    Function* fn = node->func;
    if (!fn) {
        unsupported("メソッド呼び出しの解決先がありません");
    }
    V args[MAX_PARAMS];
    int n = 0;
    args[n++] = gen_expr(node->left_child);
    if (node->own_recv) {
        call_function(node, fn, args, n);
        if (node->fit_array_capacity) {
            fit_array_capacity(args[0]);
        }
        return args[0];
    }
    if (pins_receiver(node)) {
        pin_receiver_record(node, args[0]);
    }
    for (Node* a = node->args; a; a = a->next) {
        if (n == MAX_PARAMS) {
            unsupported("引数が多すぎます");
        }
        args[n++] = gen_expr(a);
    }
    V result = call_function(node, fn, args, n);
    release_closure_args(node->args, args + 1);
    if (pins_receiver(node)) {
        unpin_receiver_record(node);
    }
    return result;
}

// ---- 配列の生成・操作 ----

static V gen_array_literal(Node* node) {
    Type* t = node->type;
    if (!elem_supported(t)) {
        unsupported("この要素型の配列リテラル");
    }
    int es = elem_stride(t);
    int n = node->array_len;
    V arr = rt_call('p', "spell_array_alloc", "ii", v_const(n), v_const(es));
    int i = 0;
    for (Node* e = node->body; e; e = e->next, i++) {
        V v = gen_expr(e);
        V p = tmp('p');
        ln("%s = getelementptr inbounds i8, ptr %s, i64 %d", p.s, arr.s, i * es);
        store_elem(t, p, v);
        discard_tuple_box(e, v);
    }
    return arr;
}

static V gen_newarray(Node* node) {
    Type* t = node->type;
    if (!elem_supported(t)) {
        unsupported("この要素型の [fill; n]");
    }
    int es = elem_stride(t);
    V fill = gen_expr(node->left_child);
    V n = as_i(gen_expr(node->right_child));
    if (is_wide(t->elem)) {
        if (!strcmp(fill.s, "zeroinitializer")) {
            return rt_call('p', "spell_array_zero", "ii", n, v_const(es));
        }
        V cell = stack_record(wide_bytes());
        store_place(cell, '2', fill);
        return rt_call('p', "spell_array_fill_record", "ipi", n, cell, v_const(es));
    }
    if (is_inline_tuple(t->elem)) {
        V result = rt_call('p', "spell_array_fill_record", "ipi", n, fill, v_const(es));
        discard_tuple_box(node->left_child, fill);
        return result;
    }
    if (can_drop(t->elem)) {
        set_copy_category(TUPLE_ALLOC_FILL_COPY);
        V result = rt_call('p', "spell_array_fill_ref", "ipp", n, fill, value_helper(t->elem, false));
        if (expr_is_fresh(node->left_child)) {
            drop_value(fill, t->elem);
        }
        return result;
    }
    long c;
    if (v_is_const(fill, &c) && c == 0) {
        return rt_call('p', "spell_array_zero", "ii", n, v_const(es));
    }
    const char* name = es == 1 ? "spell_array_fill8" : es == 4 ? "spell_array_fill32" : "spell_array_fill64";
    if (llkind(t->elem) == 'p') {
        return rt_call('p', "spell_array_fill64", "ii", n, as_i(fill));
    }
    if (fill.t == 'd') {
        V bits = tmp('i');
        ln("%s = bitcast double %s to i64", bits.s, fill.s);
        fill = bits;
    }
    return rt_call('p', name, "ii", n, fill);
}

static Type* array_leaf(Type* t, int* depth) {
    *depth = 0;
    while (t && t->kind == TY_ARRAY && t->elem && t->elem->kind == TY_ARRAY) {
        (*depth)++;
        t = t->elem;
    }
    return t;
}

static V gen_copy(Node* node) {
    if (!node->type || node->type->kind != TY_ARRAY) {
        unsupported("配列以外の複製");
    }
    return copy_value(gen_expr(node->left_child), node->type);
}

static V gen_append(Node* node) {
    Type* t = node->left_child->type;
    if (!elem_supported(t)) {
        unsupported("この要素型への append");
    }
    int es = elem_stride(t);
    char k;
    // 引数が外側の配列を伸ばすと要素のアドレスが古くなるため、
    // 呼び出しを含む引数は格納先より先に評価する
    bool value_first = place_can_move(node->left_child) && expr_may_call(node->args);
    V val = value_first ? gen_expr(node->args) : v_null();
    V slot = gen_place(node->left_child, &k);
    if (!value_first) {
        val = gen_expr(node->args);
    }
    V arr0 = load_place(slot, 'p');
    V len = array_len(arr0);
    V cp = tmp('p');
    ln("%s = getelementptr inbounds i8, ptr %s, i64 -16", cp.s, arr0.s);
    V cap = tmp('i');
    ln("%s = load i64, ptr %s", cap.s, cp.s);
    V full = tmp('b');
    ln("%s = icmp uge i64 %s, %s", full.s, len.s, cap.s);
    int grow = new_id(), join = new_id();
    int before = cur_label;
    term("br i1 %s, label %%L%d, label %%L%d", full.s, grow, join);
    emit_label(grow);
    V arr1 = rt_call('p', "spell_array_grow", "pii", arr0, v_const(es),
        v_const(node->append_free_old ? 1 : 0));
    ln("store ptr %s, ptr %s", arr1.s, slot.s);
    int grown = cur_label;
    br(join);
    emit_label(join);
    V arr = tmp('p');
    ln("%s = phi ptr [ %s, %%L%d ], [ %s, %%L%d ]", arr.s, arr0.s, before, arr1.s, grown);
    if (layout_rangesum_cache_active()
            && (t->elem->kind == TY_INT || t->elem->kind == TY_VAR || t->elem->kind == TY_UNKNOWN)) {
        rt_call('v', "spell_rangesum_invalidate", "p", arr);
    }
    V off = len;
    if (es != 1) {
        off = tmp('i');
        ln("%s = mul nsw i64 %s, %d", off.s, len.s, es);
    }
    V ep = tmp('p');
    ln("%s = getelementptr inbounds i8, ptr %s, i64 %s", ep.s, arr.s, off.s);
    store_elem(t, ep, val);
    discard_tuple_box(node->args, val);
    V newlen = tmp('i');
    ln("%s = add nsw i64 %s, 1", newlen.s, len.s);
    V lp = tmp('p');
    ln("%s = getelementptr inbounds i8, ptr %s, i64 -8", lp.s, arr.s);
    ln("store i64 %s, ptr %s", newlen.s, lp.s);
    return newlen;
}

// ---- 構造の複製と解放 ----

static bool can_drop(Type* type) {
    return type && (type->kind == TY_ARRAY || type->kind == TY_TUPLE
        || (type_is_owned_class(type) && !unbox_type(type)));
}

static void clear_place(V place, char kind) {
    if (kind == 'p' && place.local_slot) {
        if (!clear_is_pending(place)) {
            ensure_open();
            flush_pending_clear();
            pending_clear = place;
        }
        return;
    }
    ln("store %s zeroinitializer, ptr %s", kind_ty(kind), place.s);
}

typedef struct {
    Type* type;
    bool drop;
} ValueHelper;

static ValueHelper* value_helpers;
static int value_count, value_cap;

static V value_helper(Type* type, bool drop) {
    V callee = {.t = 'p'};
    if (is_str_type(type)) {
        strcpy(callee.s, drop ? "@spell_str_release" : "@spell_str_retain");
        return callee;
    }
    int id = 0;
    for (; id < value_count; id++) {
        ValueHelper* h = &value_helpers[id];
        if (h->drop == drop && type_strict_equals(h->type, type)) {
            break;
        }
    }
    if (id == value_count) {
        if (value_count == value_cap) {
            value_cap = value_cap ? 2 * value_cap : 32;
            value_helpers = realloc(value_helpers, sizeof(*value_helpers) * (size_t)value_cap);
        }
        value_helpers[value_count++] = (ValueHelper){type, drop};
    }
    snprintf(callee.s, sizeof(callee.s), "@value%d", id);
    return callee;
}

static V copy_value(V value, Type* type) {
    return copy_value_as(value, type, TUPLE_ALLOC_OTHER_COPY);
}

static V copy_value_as(V value, Type* type, int category) {
    if (unbox_type(type)) {
        return value;
    }
    if (type->kind == TY_ARRAY) {
        int depth;
        Type* leaf = array_leaf(type, &depth);
        if (!can_drop(leaf->elem) || is_inline_tuple(leaf->elem)) {
            return rt_call('p', "spell_array_copy", "pii", value, v_const(depth),
                v_const(elem_stride(leaf)));
        }
    }
    set_copy_category(category);
    V callee = value_helper(type, false), result = tmp('p'), source = as_p(value);
    ln("%s = call ptr %s(ptr %s)", result.s, callee.s, source.s);
    return result;
}

static void drop_value(V value, Type* type) {
    if (type->kind == TY_ARRAY) {
        int depth;
        Type* leaf = array_leaf(type, &depth);
        if (!can_drop(leaf->elem) || is_inline_tuple(leaf->elem)) {
            rt_call('v', "spell_array_free", "pi", value, v_const(depth));
            return;
        }
    }
    V callee = value_helper(type, true);
    ln("call void %s(ptr %s)", callee.s, as_p(value).s);
}

// タプルは asm 版と同じく、子タプルのレコードを親の領域内に持つ。
// src の成分を dest（0 で初期化済み）へ写す。deep なら所有する成分も複製する。
static void copy_tuple_into(V dest, V src, Type* type, bool deep) {
    for (int i = 0; i < type->count; i++) {
        Type* elem = type->elems[i];
        int off = layout_tuple_component_offset(i);
        char kind = llkind(elem);
        V value = load_place(slot_value(byte_addr(src, off), elem), kind);
        if (elem->kind == TY_TUPLE) {
            V valid = as_b(value);
            int present = new_id(), done = new_id();
            term("br i1 %s, label %%L%d, label %%L%d", valid.s, present, done);
            emit_label(present);
            V payload = byte_addr(dest, tuple_child_offset(type, i));
            store_place(byte_addr(dest, off), 'p', payload);
            copy_tuple_into(payload, value, elem, deep);
            br(done);
            emit_label(done);
            continue;
        }
        if (deep && can_drop(elem)) {
            value = copy_value(value, elem);
        }
        slot_init(dest, off, is_wide(elem) ? tuple_wide_offset(type, i) : 0, elem, value);
    }
}

// 所有する成分だけを解放する（子レコード自体は親と一緒に解放される）。
static void drop_tuple_components(V record, Type* type) {
    for (int i = 0; i < type->count; i++) {
        Type* elem = type->elems[i];
        if (elem->kind == TY_TUPLE) {
            if (type_inline_eligible(elem)) continue;
            // 未格納の子領域は 0 のままなので、そのまま辿れる。
            drop_tuple_components(byte_addr(record, tuple_child_offset(type, i)), elem);
        } else if (can_drop(elem)) {
            drop_value(load_place(byte_addr(record, layout_tuple_component_offset(i)), 'p'), elem);
        }
    }
}

static void emit_enum_payloads(Type* type, Class* klass, V src, V dest, bool drop) {
    V tag = load_place(src, 'i');
    for (EnumVariant* variant = klass->variants; variant; variant = variant->next) {
        Type* payloads[MAX_PARAMS];
        bool has_owned = false;
        for (int i = 0; i < variant->npayload; i++) {
            payloads[i] = enum_payload_type(type, variant, i);
            // 2 語の中身は、複製したら自分のレコードを指し直す
            has_owned |= can_drop(payloads[i]) || (!drop && is_wide(payloads[i]));
        }
        if (!has_owned) continue;
        V matches = tmp('b');
        ln("%s = icmp eq i64 %s, %d", matches.s, tag.s, variant->tag);
        int present = new_id(), done = new_id();
        term("br i1 %s, label %%L%d, label %%L%d", matches.s, present, done);
        emit_label(present);
        for (int i = 0; i < variant->npayload; i++) {
            Type* payload = payloads[i];
            int offset = layout_tuple_component_offset(i + 1);
            if (!drop && is_wide(payload)) {
                store_place(byte_addr(dest, offset), 'p',
                    byte_addr(dest, enum_wide_offset(type, klass, variant, i)));
            }
            if (!can_drop(payload)) continue;
            V child = load_place(byte_addr(src, offset), 'p');
            if (drop) {
                drop_value(child, payload);
            } else {
                store_place(byte_addr(dest, offset), 'p', copy_value(child, payload));
            }
        }
        br(done);
        emit_label(done);
    }
}

static void emit_value_helpers(void) {
    for (int id = 0; id < value_count; id++) {
        ValueHelper helper = value_helpers[id];
        Type* type = helper.type;
        bool drop = helper.drop;
        V src = {.t = 'p', .s = "%src"};
        fn_begin(NULL);
        if (type->kind == TY_ARRAY) {
            Type* elem = type->elem;
            if (can_drop(elem) && !is_inline_tuple(elem)) {
                V callback = value_helper(elem, drop);
                if (!drop) set_copy_category(TUPLE_ALLOC_ARRAY_ELEM_COPY);
                if (drop) {
                    rt_call('v', "spell_array_drop_ref", "pp", src, callback);
                    term("ret void");
                } else {
                    V result = rt_call('p', "spell_array_copy_ref", "pp", src, callback);
                    term("ret ptr %s", result.s);
                }
            } else if (drop) {
                rt_call('v', "spell_array_free", "pi", src, v_const(0));
                term("ret void");
            } else {
                V result = rt_call('p', "spell_array_copy", "pii", src, v_const(0),
                    v_const(elem_stride(type)));
                term("ret ptr %s", result.s);
            }
        } else {
            int present = new_id(), absent = new_id();
            V valid = as_b(src);
            term("br i1 %s, label %%L%d, label %%L%d", valid.s, present, absent);
            emit_label(absent);
            term(drop ? "ret void" : "ret ptr null");
            emit_label(present);
            if (drop && type->kind != TY_TUPLE && effect_record_pinned(type)) {
                V held = as_b(rt_call('i', "spell_pin_hold", "p", src));
                int kept = new_id(), release = new_id();
                term("br i1 %s, label %%L%d, label %%L%d", held.s, kept, release);
                emit_label(kept);
                term("ret void");
                emit_label(release);
            }
            bool tuple = type->kind == TY_TUPLE;
            Class* klass = tuple ? NULL : layout_class(type);
            int bytes = tuple ? tuple_bytes(type) : instance_bytes(type, klass);
            V result = v_null();
            if (!drop && tuple) {
                result = heap_record(bytes);
                if (count_tuple_allocs) {
                    V category = tmp('i'), slot = tmp('p');
                    ln("%s = load i64, ptr @tuple_category", category.s);
                    ln("%s = getelementptr i64, ptr @tuple_counts, i64 %s", slot.s, category.s);
                    count_tuple_slot(slot);
                }
                copy_tuple_into(result, src, type, true);
            } else if (!drop) {
                result = inst_record(bytes);
                record_move(result, src, bytes);
            }
            if (tuple) {
                if (drop) drop_tuple_components(src, type);
            } else if (type_is_enum_class(type)) {
                emit_enum_payloads(type, klass, src, result, drop);
            } else if (klass) {
                for (Field* field = klass->fields; field; field = field->next) {
                    if (field_tuple_inline(field)) {
                        if (!drop) {
                            V dest = byte_addr(result, field->offset);
                            V child = load_place(byte_addr(src, field->offset), 'p');
                            V present = as_b(child), fixed = tmp('p'), data = byte_addr(dest, layout_word_bytes());
                            ln("%s = select i1 %s, ptr %s, ptr null", fixed.s, present.s, data.s);
                            store_place(dest, 'p', fixed);
                        }
                    } else if (is_wide(field->type)) {
                        if (!drop) {
                            store_place(byte_addr(result, field->offset), 'p',
                                byte_addr(result, field_wide_offset(klass, field)));
                        }
                    } else if (can_drop(field->type)) {
                        V child = load_place(byte_addr(src, field->offset), 'p');
                        if (drop) {
                            drop_value(child, field->type);
                        } else {
                            store_place(byte_addr(result, field->offset), 'p',
                                copy_value_as(child, field->type, TUPLE_ALLOC_NESTED_COPY));
                        }
                    }
                }
            }
            if (drop) {
                if (tuple) {
                    rt_call('v', "spell_record_free", "p", src);
                } else {
                    rt_call('v', "spell_inst_free", "pi", src, v_const(bytes));
                }
                term("ret void");
            } else {
                term("ret ptr %s", result.s);
            }
        }
        buf_printf(&out_fns, "define internal %s @value%d(ptr %%src) {\nL%d:\n",
            drop ? "void" : "ptr", id, entry_label);
        buf_putn(&out_fns, body_buf.p, body_buf.n);
        buf_puts(&out_fns, "}\n\n");
    }
}

static void release_value(V place, char kind, Type* type) {
    // 直前のクリアとの間に命令がないので、ここで読むのは空のスロット
    if (kind == 'p' && clear_is_pending(place)) {
        return;
    }
    V value = load_place(place, kind);
    if (is_str_type(type)) {
        rt_call('v', "spell_str_release", "p", value);
    } else {
        drop_value(value, type);
    }
}

static V flag_place(int offset) {
    V place = slot_ptr(offset, 'i');
    Slot* slot = find_slot(offset);
    if (!slot->drop_initialized) {
        buf_printf(&entry_buf, "  store i64 0, ptr %s\n", place.s);
        slot->drop_initialized = true;
    }
    return place;
}

static void release_instance(V place, Type* type, int flag) {
    int live = -1, done = -1;
    if (flag) {
        V owned = as_b(load_place(flag_place(flag), 'i'));
        live = new_id();
        done = new_id();
        term("br i1 %s, label %%L%d, label %%L%d", owned.s, live, done);
        emit_label(live);
    }
    release_value(place, 'p', type);
    if (flag) {
        clear_place(flag_place(flag), 'i');
        br(done);
        emit_label(done);
    }
}

static void release_locals(DropVar* drops) {
    for (DropVar* d = drops; d; d = d->next) {
        int param = layout_param_index(d->offset);
        if (param >= 0 && param < cur_fn->nparams && cur_fn->param_borrow[param] == BORROW_RW) {
            continue;
        }
        if (unbox_type(d->type) || (!can_drop(d->type) && (!d->type || d->type->kind != TY_CLASS))) {
            continue;
        }
        V place = slot_ptr(d->offset, 'p');
        Slot* slot = find_slot(d->offset);
        // 2 語の値とオフセットを分け合うスロットは、この変数の種別で読み書きする
        char stored = slot->kind == '2' ? llkind(d->type) : slot->kind;
        if (!slot->drop_initialized && d->offset > layout_param_area_bytes(cur_fn->nparams)) {
            const char* zero = stored == 'p' ? "null" : "0";
            buf_printf(&entry_buf, "  store %s %s, ptr %s\n", kind_ty(stored), zero, place.s);
            slot->drop_initialized = true;
        }
        if (d->type->kind == TY_CLASS && !is_str_type(d->type)) {
            release_instance(place, d->type, d->flag_off);
        } else {
            release_value(place, stored, d->type);
        }
        clear_place(place, 'p');
    }
}

static void release_scopes(Scope* stop) {
    for (Scope* s = scope; s != stop; s = s->parent) {
        release_locals(s->drops);
    }
}

// ---- 代入 ----

static V inline_local(Node* node) {
    if (node->kind == ND_LVAR) {
        for (InlineLocal* local = cur_fn->inline_locals; local; local = local->next) {
            if (local->slot_offset == node->offset) {
                V ptr = {.t = 'p'};
                snprintf(ptr.s, sizeof(ptr.s), "%%tuple%d", local->slot_offset);
                return ptr;
            }
        }
    }
    return v_null();
}

static V mutation_place(Node* node, char* kind, V* cached_array) {
    *cached_array = v_null();
    if (index_may_cache(node)) {
        *kind = llkind(index_array_type(node)->elem);
        return index_addr(node, cached_array);
    }
    return gen_place(node, kind);
}

// debug では [u8] / [i32] へ収まらない値の格納を止める
static void check_packed_store(Node* left, V val) {
    Type* array = left->left_child->type;
    Type* elem = array->elem;
    int es = layout_array_elem_stride(array);
    V bad = tmp('b');
    if (es == 1 && elem && elem->kind == TY_U8) {
        ln("%s = icmp ugt i64 %s, 255", bad.s, as_i(val).s);
    } else if (es == 4 && elem && elem->kind == TY_I32) {
        V value = as_i(val), low = tmp('i'), wide = tmp('i');
        ln("%s = trunc i64 %s to i32", low.s, value.s);
        ln("%s = sext i32 %s to i64", wide.s, low.s);
        ln("%s = icmp ne i64 %s, %s", bad.s, wide.s, value.s);
    } else {
        return;
    }
    fail_if(bad, left, SPELL_ERR_RANGE, NULL);
}

// 配列の `x += y`（iadd_inplace）。`x = x + y` の連結を作らず、x の末尾へ
// y の要素を足す。評価順は複合代入の代入と同じ（退避と範囲検査、y、格納先）
static V gen_array_iadd(Node* node) {
    Node* left = node->left_child;
    Type* type = left->type;
    char k;
    V place, cached_array;
    if (node->opassign_hoisted) {
        place = mutation_place(left, &k, &cached_array);
    }
    V source = gen_expr(node->right_child->args);
    // 要素が所有物を持つ配列は、束縛と同じ複製を作ってから要素を移す
    bool owned = type->elem->kind == TY_ARRAY
        || (can_drop(type->elem) && !is_inline_tuple(type->elem));
    if (owned) {
        source = copy_value(source, type);
    }
    if (!node->opassign_hoisted || node->reresolve) {
        place = mutation_place(node->reresolve ? node->reresolve : left, &k, &cached_array);
    }
    if (strcmp(cached_array.s, "null")) {
        rt_call('v', "spell_rangesum_invalidate", "p", cached_array);
    }
    emit_location(node->tok);
    V array = load_place(place, 'p');
    V result = rt_call('p', "spell_array_extend", "ppii", array, source,
        v_const(elem_stride(type)), v_const(node->iadd_free_old));
    store_place(place, 'p', result);
    if (owned) {
        // 要素は移したので、複製の外側のブロックだけを解放する
        rt_call('v', "spell_array_free", "pi", source, v_const(0));
    }
    return result;
}

static V gen_assign(Node* node) {
    if (node->iadd_inplace) {
        return gen_array_iadd(node);
    }
    Node* left = node->left_child;
    Type* rt = node->right_child->type;
    char k;
    V place, cached_array;
    if (node->opassign_hoisted) {
        place = mutation_place(left, &k, &cached_array);
    }
    V val = gen_expr(node->right_child);
    // 複合代入の退避を先に済ませ、実際の格納先は右辺の評価後に辿る。
    if (!node->opassign_hoisted || node->reresolve) {
        place = mutation_place(node->reresolve ? node->reresolve : left, &k, &cached_array);
    }
    if (strcmp(cached_array.s, "null")) {
        rt_call('v', "spell_rangesum_invalidate", "p", cached_array);
    }
    if (node->drop_box && node->drop_old) {
        rt_call('v', "spell_record_free", "p", load_place(place, 'p'));
    } else if (node->drop_old && can_drop(left->type)) {
        release_value(place, k, left->type);
    }
    if (node->gen_old && !unbox_type(left->type)) {
        release_instance(place, left->type, node->gen_flag_off);
    }
    if (is_inline_tuple(rt) && !node->multi_save) {
        V storage = inline_local(left);
        if ((left->kind == ND_GVAR && global_tuple_inline(left))
                || (left->kind == ND_MEMBER && field_tuple_inline(member_field(left)))) {
            storage = byte_addr(place, layout_word_bytes());
        }
        bool has_storage = strcmp(storage.s, "null") != 0;
        bool inline_capture = left->kind == ND_CAPVAR && capture_tuple_inline(find_capture(left->offset));
        if (has_storage || inline_capture || left->kind == ND_INDEX || left->kind == ND_UNARY) {
            V dest = has_storage ? storage : place;
            record_move(dest, val, layout_tuple_record_bytes(rt));
            discard_tuple_box(node->right_child, val);
            if (has_storage) store_place(place, 'p', dest);
            return dest;
        }
        if (!tuple_boxed(node->right_child)) {
            V box = heap_tuple(rt, TUPLE_ALLOC_BOXED_STORE);
            record_move(box, val, layout_tuple_record_bytes(rt));
            val = box;
        }
    }
    // 型の無い退避スロットは、置いた値の幅を引き継ぐ
    if (left->kind == ND_LVAR && untyped(left->type) && !is_rw_param(left)) {
        Slot* slot = find_slot(left->offset);
        slot->holds_wide = val.t == '2';
        if (slot->holds_wide) {
            slot->wide = true;
            k = '2';
        } else if (k == '2') {
            k = 'i';
        }
    }
    if (debug_checks && left->kind == ND_INDEX && left->left_child->type) {
        check_packed_store(left, val);
    }
    if (left->kind == ND_INDEX) {
        store_elem(index_array_type(left), place, val);
    } else {
        val = coerce(val, k);
        store_place(place, k, val);
    }
    if (node->gen_flag_off) {
        store_place(flag_place(node->gen_flag_off), 'i', v_const(node->gen_arm == 1));
    }
    if (node->multi_move) {
        Node* src = node->right_child;
        if (src->kind == ND_LVAR || src->kind == ND_GVAR) {
            char src_kind;
            V src_place = gen_place(src, &src_kind);
            clear_place(src_place, src_kind);
        }
    }
    return val;
}

// ---- 制御構文 ----

static V gen_if_value(Node* node, bool want_value) {
    if (node->eager_select) {
        V cond = as_b(gen_cond(node->cond));
        V yes = as_i(gen_expr(node->then));
        V no = as_i(gen_expr(node->els));
        V result = tmp('i');
        ln("%s = select i1 %s, i64 %s, i64 %s, !unpredictable !{}",
            result.s, cond.s, yes.s, no.s);
        return result;
    }
    if (is_unit(node->type)) {
        want_value = false;
    }
    int then_l = new_id(), else_l = new_id(), end_l = new_id();
    V c = as_b(gen_cond(node->cond));
    term("br i1 %s, label %%L%d, label %%L%d", c.s, then_l, node->els || want_value ? else_l : end_l);
    char kind = llkind(node->type);
    V tv = v_const(0), ev = v_const(0);
    if (is_value_kind(kind)) {
        tv = ev = v_zero(kind);
    }
    int t_end = -1, e_end = -1;
    bool t_open = false, e_open = false;

    emit_label(then_l);
    if (want_value) {
        tv = gen_expr(node->then);
        if (!terminated) {
            tv = coerce(tv, kind);
        }
    } else {
        gen_stmt(node->then);
    }
    t_open = !terminated;
    t_end = cur_label;
    if (t_open) {
        br(end_l);
    }

    if (node->els || want_value) {
        emit_label(else_l);
        if (node->els) {
            if (want_value) {
                ev = gen_expr(node->els);
                if (!terminated) {
                    ev = coerce(ev, kind);
                }
            } else {
                gen_stmt(node->els);
            }
        } else if (kind == 'p') {
            ev = v_null();
        }
        e_open = !terminated;
        e_end = cur_label;
        if (e_open) {
            br(end_l);
        }
    }
    emit_label(end_l);
    if (!want_value) {
        return v_const(0);
    }
    if (t_open && e_open) {
        V r = tmp(kind);
        ln("%s = phi %s [ %s, %%L%d ], [ %s, %%L%d ]", r.s, kind_ty(kind), tv.s, t_end, ev.s, e_end);
        return r;
    }
    if (t_open) {
        return tv;
    }
    if (e_open) {
        return ev;
    }
    return v_zero(kind);
}

static void gen_while(Node* node) {
    int begin = new_id(), body = new_id(), cont = new_id(), end = new_id();
    Loop loop = {.brk = end, .cont = cont, .scope = scope, .next = loops};
    br(begin);
    emit_label(begin);
    emit_location(node->tok);
    V c = as_b(gen_cond(node->cond));
    term("br i1 %s, label %%L%d, label %%L%d", c.s, body, end);
    emit_label(body);
    loops = &loop;
    gen_stmt(node->then);
    if (!terminated) {
        br(cont);
    }
    emit_label(cont);
    for (Node* upd = node->inc; upd; upd = upd->next) {
        gen_stmt(upd);
    }
    loops = loop.next;
    br(begin);
    emit_label(end);
}

static Loop* loop_at(int depth) {
    Loop* lp = loops;
    for (int i = 1; i < depth && lp; i++) {
        lp = lp->next;
    }
    if (!lp) {
        error_plain("ここでは`break`/`continue`を使えません");
    }
    return lp;
}

static void gen_return(Node* node) {
    V v = node->left_child ? gen_expr(node->left_child) : v_const(0);
    if (terminated) {
        return;
    }
    if (inline_return(cur_fn)) {
        V result = {.t = 'p', .s = "%result"};
        record_move(result, v, layout_tuple_record_bytes(cur_fn->return_type));
        discard_tuple_box(node->left_child, v);
    }
    if (node->ret_move_offset) {
        V place = slot_ptr(node->ret_move_offset, 'p');
        clear_place(place, find_slot(node->ret_move_offset)->kind);
    }
    release_scopes(NULL);
    release_locals(cur_fn->drop_vars);
    // 残ったクリアはこの関数のスタックに対する最後のアクセス
    pending_clear = (V){0};
    restore_location();
    if (cur_ret == 'v') {
        term("ret void");
        return;
    }
    if (cur_ret == '4') {
        V i = as_i(v);
        V t = tmp('i');
        ln("%s = trunc i64 %s to i32", t.s, i.s);
        term("ret i32 %s", t.s);
        return;
    }
    v = coerce(v, cur_ret);
    term("ret %s %s", kind_ty(cur_ret), v.s);
}

// ---- 式 ----

// ノードの成分を record へ評価する。子タプルは親の領域内に作る。
static void gen_tuple_components(V record, Node* node) {
    Type* type = node->type;
    int i = 0;
    for (Node* arg = node->args; arg; arg = arg->next, i++) {
        Type* elem = type->elems[i];
        if (elem->kind != TY_TUPLE) {
            V value = gen_expr(arg);
            slot_init(record, layout_tuple_component_offset(i),
                is_wide(elem) ? tuple_wide_offset(type, i) : 0, elem, value);
            continue;
        }
        V slot = byte_addr(record, layout_tuple_component_offset(i));
        V payload = byte_addr(record, tuple_child_offset(type, i));
        if (arg->kind == ND_TUPLE) {
            gen_tuple_components(payload, arg);
            store_place(slot, 'p', payload);
            continue;
        }
        // 束縛コピーは親の領域へ直接行う。それ以外の箱は成分を移して外箱だけ解放する。
        bool scalar = type_inline_eligible(elem);
        bool direct_copy = arg->kind == ND_TCOPY && (!scalar || arg->temp_offset);
        Node* source = direct_copy ? arg->left_child : arg;
        V value = gen_expr(source);
        bool boxed = tuple_boxed(source) || (!scalar && !direct_copy);
        V valid = as_b(value);
        int present = new_id(), done = new_id();
        term("br i1 %s, label %%L%d, label %%L%d", valid.s, present, done);
        emit_label(present);
        store_place(slot, 'p', payload);
        copy_tuple_into(payload, value, elem, direct_copy);
        if (boxed) {
            rt_call('v', "spell_record_free", "p", value);
        }
        br(done);
        emit_label(done);
    }
}

static V gen_tuple(Node* node) {
    Type* type = node->type;
    int bytes = tuple_bytes(type);
    V result;
    if (is_inline_tuple(type) && node->temp_offset) {
        result = stack_record(bytes);
    } else {
        result = heap_tuple(type, TUPLE_ALLOC_LITERAL);
    }
    // 子の欠けた成分を 0 に保つ（再利用するスタック領域のため）。
    if (bytes > type->count * layout_word_bytes()) {
        rt_call('v', "spell_record_zero", "pi", result, v_const(bytes));
    }
    gen_tuple_components(result, node);
    return result;
}

static V gen_tuple_copy(Node* node) {
    V src = gen_expr(node->left_child);
    if (!is_inline_tuple(node->type)) {
        return copy_value_as(src, node->type, TUPLE_ALLOC_INDEPENDENT_COPY);
    }
    if (node->kind == ND_TBOX && tuple_boxed(node->left_child)) {
        return src;
    }
    int bytes = layout_tuple_record_bytes(node->type);
    V result = node->kind == ND_TCOPY && node->temp_offset ? stack_record(bytes)
        : heap_tuple(node->type, node->kind == ND_TBOX ? (int)node->val : TUPLE_ALLOC_INDEPENDENT_COPY);
    record_move(result, src, bytes);
    discard_tuple_box(node->left_child, src);
    return result;
}

static V gen_enum_make(Node* node) {
    Class* klass = layout_class(node->type);
    EnumVariant* variant = klass->variants;
    while (variant && variant->tag != node->val) {
        variant = variant->next;
    }
    V result = inst_record(instance_bytes(node->type, klass));
    store_place(result, 'i', v_const(node->val));
    int i = 1;
    for (Node* arg = node->args; arg; arg = arg->next, i++) {
        V value = gen_expr(arg);
        if (is_inline_tuple(arg->type) && !tuple_boxed(arg)) {
            value = copy_value(value, arg->type);
        }
        Type* payload = variant && i <= variant->npayload
            ? enum_payload_type(node->type, variant, i - 1) : arg->type;
        bool wide = is_wide(payload);
        slot_init(result, layout_tuple_component_offset(i),
            wide ? enum_wide_offset(node->type, klass, variant, i - 1) : 0,
            wide ? payload : arg->type, value);
    }
    return result;
}

static V gen_exchange(Node* node) {
    char lk, rk;
    V lp = gen_place(node->left_child, &lk), rp = gen_place(node->right_child, &rk);
    V lv = load_place(lp, lk), rv = load_place(rp, rk);
    store_place(lp, lk, rv);
    store_place(rp, rk, lv);
    int lf = node->gen_flag_off, rf = node->save_offset;
    if (lf && rf) {
        V l = flag_place(lf), r = flag_place(rf);
        V a = load_place(l, 'i'), b = load_place(r, 'i');
        store_place(l, 'i', b);
        store_place(r, 'i', a);
    } else if (lf || rf) {
        clear_place(flag_place(lf ? lf : rf), 'i');
    }
    return node->left_child->kind == ND_INDEX ? rv : v_const(0);
}

static void gen_case_reset(void) {
    for (CaseResetVar* v = case_reset_vars; v; v = v->next) {
        Node probe = {.kind = ND_GVAR, .name = v->name, .len = v->len};
        Type* type = find_global_type(&probe);
        char kind;
        V place = gen_place(&probe, &kind);
        if (v->free_it && can_drop(type) && !global_tuple_inline(&probe)) {
            release_value(place, kind, type);
        }
        clear_place(place, kind);
    }
}

static void shape_word(Buf* buf, int32_t value) {
    buf_putn(buf, (const char*)&value, sizeof(value));
}

static void shape_rewind(Buf* b, size_t pos) {
    b->n = pos;
    b->p[pos] = 0;
}

static bool range_shape(Buf* buf, Type* type, Class** path, int depth) {
    if (!type) return false;
    if (type->kind == TY_ARRAY || type->kind == TY_ADDR) {
        Type* elem = type->elem;
        if (type->kind == TY_ARRAY && elem
                && (elem->kind == TY_INT || elem->kind == TY_UNKNOWN || elem->kind == TY_VAR)) {
            shape_word(buf, RS_INT_ARRAY);
            return true;
        }
        size_t start = buf->n;
        shape_word(buf, type->kind == TY_ARRAY ? RS_ARRAY : RS_ADDR);
        if (range_shape(buf, elem, path, depth)) return true;
        shape_rewind(buf, start);
        return false;
    }
    if (type->kind != TY_CLASS && type->kind != TY_TUPLE) return false;
    Class* klass = type->kind == TY_CLASS && type->klass ? layout_class(type) : NULL;
    if (klass) {
        for (int i = 0; i < depth; i++) {
            if (path[i] == klass) return false;
        }
        if (depth == 16) return false;
        path[depth++] = klass;
    }
    size_t start = buf->n;
    shape_word(buf, RS_RECORD);
    shape_word(buf, 0);
    int32_t count = 0;
    Field* field = klass ? klass->fields : NULL;
    for (int i = 0; field || (type->kind == TY_TUPLE && i < type->count); i++) {
        size_t entry = buf->n;
        Type* child = field ? field->type : type->elems[i];
        shape_word(buf, field ? field->offset : layout_tuple_component_offset(i));
        if (range_shape(buf, child, path, depth)) {
            count++;
        } else {
            shape_rewind(buf, entry);
        }
        if (field) field = field->next;
    }
    if (count == 0) {
        shape_rewind(buf, start);
        return false;
    }
    memcpy(buf->p + start + sizeof(int32_t), &count, sizeof(count));
    return true;
}

static void disable_rangesum(V data, Type* type) {
    Buf shape = {0};
    Class* path[16];
    if (range_shape(&shape, type, path, 0)) {
        if (shape.n == sizeof(int32_t)) {
            rt_call('v', "spell_rangesum_disable", "p", data);
        } else {
            int id = range_shape_count++;
            size_t n = shape.n / sizeof(int32_t);
            buf_printf(&out_globals, "@shape%d = private constant [%zu x i32] [", id, n);
            for (size_t i = 0; i < n; i++) {
                int32_t value;
                memcpy(&value, shape.p + i * sizeof(value), sizeof(value));
                buf_printf(&out_globals, "%si32 %d", i ? ", " : "", value);
            }
            buf_puts(&out_globals, "], align 4\n");
            V desc = {.t = 'p'};
            snprintf(desc.s, sizeof(desc.s), "@shape%d", id);
            rt_call('p', "spell_rangesum_disable_nested", "pp", data, desc);
        }
    }
    free(shape.p);
}

static V gen_rangesum(Node* node) {
    if (node->val >= 3) {
        bool address = node->val == 4;
        char kind;
        V value = address ? gen_place(node->left_child, &kind) : gen_expr(node->left_child);
        if (layout_rangesum_cache_active()) {
            disable_rangesum(address ? load_place(value, kind) : value, node->aux_type);
        }
        return value;
    }
    V array = gen_expr(node->left_child), lo, hi, incl;
    if (node->val == 2) {
        V range = gen_expr(node->args);
        lo = load_place(range, 'i');
        hi = load_place(byte_addr(range, layout_word_bytes()), 'i');
        incl = load_place(byte_addr(range, 2 * layout_word_bytes()), 'i');
    } else {
        lo = gen_expr(node->args);
        hi = gen_expr(node->right_child);
        incl = v_const(node->val);
    }
    return rt_call('i', "spell_rangesum", "piii", array, lo, hi, incl);
}

static V gen_expr(Node* n) {
    if (!n->scope_drops) {
        return gen_expr_checked(n);
    }
    Scope inner = {.drops = n->scope_drops, .parent = scope};
    scope = &inner;
    V result = gen_expr_checked(n);
    if (!terminated) {
        release_locals(inner.drops);
    }
    scope = inner.parent;
    return result;
}

// 真偽値として使う式 → i1
static V gen_cond(Node* n) {
    if (n->kind == ND_BINOP) {
        BinOp op = n->op.binop;
        if (op == OP_AND || op == OP_OR) {
            return logical(op == OP_AND, n);
        }
        if (op == OP_EQ || op == OP_NE || op == OP_LT || op == OP_LE) {
            return gen_binop(n);
        }
    }
    if (n->kind == ND_UNARY && n->op.unop == OP_NOT) {
        V c = as_b(gen_cond(n->left_child));
        V r = tmp('b');
        ln("%s = xor i1 %s, true", r.s, c.s);
        return r;
    }
    return as_b(gen_expr(n));
}

static V gen_expr_checked(Node* n) {
    switch (n->kind) {
        case ND_FLOAT: return v_float(n->fval);
        case ND_FLOP: return gen_flop(n);
        case ND_TOFLOAT: return coerce(gen_expr(n->left_child), 'd');
        case ND_NUM:
        case ND_INFLIT:
            return v_const(n->val);
        case ND_BOOL:
            return v_const(n->val ? 1 : 0);
        case ND_LVAR:
        case ND_GVAR: {
            char k;
            V p = gen_place(n, &k);
            V value = load_place(p, k);
            if (n->move_read) {
                clear_place(p, k);
            }
            if (n->gen_clear_off) {
                clear_place(flag_place(n->gen_clear_off), 'i');
            }
            return value;
        }
        case ND_BINOP: {
            V r = gen_binop(n);
            return r;
        }
        case ND_SATOP: return gen_satop(n);
        case ND_WIDEN: {
            V a = gen_expr(n->left_child);
            return rt_call('i', "spell_widen", "i", a);
        }
        case ND_TOINT:
            return as_i(gen_expr(n->left_child));
        case ND_UNARY: {
            switch (n->op.unop) {
                case OP_POPCOUNT:
                    return rt_call('i', "llvm.ctpop.i64", "i", gen_expr(n->left_child));
                case OP_CTZ:
                case OP_CTZNZ: {
                    V a = as_i(gen_expr(n->left_child));
                    V r = tmp('i');
                    // ctz(0) は 64。bits の高速経路ではループ条件が非ゼロを保証する
                    ln("%s = call i64 @llvm.cttz.i64(i64 %s, i1 %s)", r.s, a.s,
                        n->op.unop == OP_CTZNZ ? "true" : "false");
                    return r;
                }
                case OP_NOT: {
                    V c = gen_cond(n);
                    return c;
                }
                case OP_BITNOT: {
                    V a = as_i(gen_expr(n->left_child));
                    V r = tmp('i');
                    ln("%s = xor i64 %s, -1", r.s, a.s);
                    return r;
                }
                case OP_ADDR: {
                    Node* t = n->left_child;
                    char k;
                    V p;
                    if (index_may_cache(t)) {
                        V array;
                        p = index_addr(t, &array);
                        rt_call('v', n->val ? "spell_rangesum_invalidate" : "spell_rangesum_disable", "p", array);
                    } else {
                        p = gen_place(t, &k);
                    }
                    if (is_inline_tuple(t->type) && !n->borrow_addr
                            && t->kind != ND_INDEX && t->kind != ND_UNARY) {
                        p = load_place(p, 'p');
                    }
                    if (n->gen_clear_off) {
                        clear_place(flag_place(n->gen_clear_off), 'i');
                    }
                    return p;
                }
                case OP_DEREF: {
                    char k;
                    V p = gen_place(n, &k);
                    return is_inline_tuple(n->type) ? p : load_place(p, k);
                }
            }
            break;
        }
        case ND_ASSIGN: return gen_assign(n);
        case ND_FUNCREF:
        case ND_LAMBDA: return gen_function_value(n);
        case ND_VCALL: return gen_vcall(n);
        case ND_CAPVAR: {
            Capture* capture = find_capture(n->offset);
            V place = capture_place(capture);
            return capture_tuple_inline(capture) ? place : load_place(place, llkind(n->type));
        }
        case ND_EXCHANGE_SLOTS: return gen_exchange(n);
        case ND_CASE_RESET: gen_case_reset(); return v_const(0);
        case ND_COPY: return gen_copy(n);
        case ND_VCOPY: return copy_value(gen_expr(n->left_child), n->type);
        case ND_TUPLE: return gen_tuple(n);
        case ND_TCOPY:
        case ND_TBOX: return gen_tuple_copy(n);
        case ND_ENUM_MAKE: return gen_enum_make(n);
        case ND_ENUM_TAG: return load_place(gen_expr(n->left_child), 'i');
        case ND_ENUM_FIELD: {
            V slot = byte_addr(gen_expr(n->left_child), layout_tuple_component_offset(1 + (int)n->val));
            return load_place(slot_value(slot, n->type), llkind(n->type));
        }
        case ND_TINDEX: {
            char k;
            V place = gen_place(n, &k);
            return load_place(place, k);
        }
        case ND_UNPACK_LEN: {
            V value = gen_expr(n->left_child);
            V valid = compare("eq", array_len(value), v_const(n->val));
            int good = new_id(), bad = new_id();
            term("br i1 %s, label %%L%d, label %%L%d", valid.s, good, bad);
            emit_label(bad);
            if (debug_checks) {
                debug_error(n->tok, SPELL_ERR_UNPACK);
            } else {
                rt_noreturn("spell_unpack_error");
            }
            emit_label(good);
            return value;
        }
        case ND_INDEX: {
            V p = index_addr(n, NULL);
            return load_elem(index_array_type(n), p);
        }
        case ND_LEN: {
            V a = gen_expr(n->left_child);
            return array_len(a);
        }
        case ND_ARRAY: return gen_array_literal(n);
        case ND_NEWARRAY: return gen_newarray(n);
        case ND_APPEND: return gen_append(n);
        case ND_FUNCALL: return gen_funcall(n);
        case ND_MCALL: return gen_mcall(n);
        case ND_MEMBER: {
            if (n->func) {
                V recv = gen_expr(n->left_child);
                if (pins_receiver(n)) {
                    pin_receiver_record(n, recv);
                }
                V result = call_function(n, n->func, &recv, 1);
                if (pins_receiver(n)) {
                    unpin_receiver_record(n);
                }
                return result;
            }
            if (member_unboxed(n)) {
                return value_field(gen_expr(n->left_child), n->offset, llkind(n->type));
            }
            char k;
            V p = gen_place(n, &k);
            return load_place(p, k);
        }
        case ND_MINMAX: {
            char k = llkind(n->type);
            V acc = coerce(gen_expr(n->args), k);
            for (Node* a = n->args->next; a; a = a->next) {
                V b = coerce(gen_expr(a), k);
                V c = tmp('b');
                if (n->func) {
                    V args[] = {n->val ? b : acc, n->val ? acc : b};
                    emit_location(n->tok);
                    c = as_b(call_function(NULL, n->func, args, 2));
                } else if (is_inline_tuple(n->type)) {
                    V same = as_b(v_const(1));
                    c = as_b(v_const(0));
                    for (int i = 0; i < n->type->count; i++) {
                        int off = layout_tuple_component_offset(i);
                        V x = load_place(byte_addr(b, off), 'i'), y = load_place(byte_addr(acc, off), 'i');
                        V better = compare(n->val ? "slt" : "sgt", x, y);
                        V first = tmp('b'), next = tmp('b');
                        ln("%s = and i1 %s, %s", first.s, same.s, better.s);
                        ln("%s = or i1 %s, %s", next.s, c.s, first.s);
                        c = next;
                        V eq = compare("eq", x, y);
                        V prefix = tmp('b');
                        ln("%s = and i1 %s, %s", prefix.s, same.s, eq.s);
                        same = prefix;
                    }
                } else if (k == 'd') {
                    ln("%s = fcmp %s double %s, %s", c.s, n->val ? "olt" : "ogt", b.s, acc.s);
                } else {
                    c = compare(n->val ? "slt" : "sgt", as_i(b), as_i(acc));
                }
                V r = tmp(k);
                ln("%s = select i1 %s, %s %s, %s %s",
                    r.s, c.s, kind_ty(k), b.s, kind_ty(k), acc.s);
                acc = r;
            }
            return acc;
        }
        case ND_POW: {
            V a = gen_expr(n->left_child);
            V e = gen_expr(n->right_child);
            if (debug_checks) {
                V file = site_file();
                return rt_call('i', "spell_pow_debug", "iipii", a, e, file,
                    v_const(token_line(n->tok)), v_const(cur_fn->from_prelude));
            }
            return rt_call('i', "spell_pow", "ii", a, e);
        }
        case ND_RANGESUM: return gen_rangesum(n);
        case ND_IF:
        case ND_CONDITIONAL: return gen_if_value(n, true);
        case ND_BLOCK: {
            Node* tail = n->body;
            if (!tail) {
                return v_const(0);
            }
            while (tail->next) {
                gen_stmt(tail);
                tail = tail->next;
            }
            if (tail->kind != ND_BLOCK) {
                emit_location(tail->tok);
            }
            V result = gen_expr(tail);
            if (n->fit_array_capacity) {
                fit_array_capacity(result);
            }
            for (Node* f = n->drop_frees; f && !terminated; f = f->next) {
                gen_stmt(f);
            }
            return result;
        }
        case ND_WHILE:
        case ND_RETURN:
        case ND_BREAK:
        case ND_CONTINUE:
        case ND_ASSERT:
        case ND_INPUT_CONSTRAINT:
            gen_stmt_body(n);
            return v_const(0);
        default:
            break;
    }
    unsupported("構文（ノード種別 %d）", (int)n->kind);
    return v_const(0);
}

static void gen_stmt(Node* n) {
    if (!n) {
        return;
    }
    if (n->kind != ND_WHILE && n->kind != ND_BLOCK) {
        emit_location(n->tok);
    }
    if (!n->scope_drops) {
        gen_stmt_body(n);
        return;
    }
    Scope inner = {.drops = n->scope_drops, .parent = scope};
    scope = &inner;
    gen_stmt_body(n);
    if (!terminated) {
        release_locals(inner.drops);
    }
    scope = inner.parent;
}

static void gen_stmt_body(Node* n) {
    switch (n->kind) {
        case ND_IF:
        case ND_CONDITIONAL:
            gen_if_value(n, false);
            return;
        case ND_WHILE:
            gen_while(n);
            return;
        case ND_BLOCK:
            for (Node* s = n->body; s; s = s->next) {
                gen_stmt(s);
            }
            for (Node* f = n->drop_frees; f && !terminated; f = f->next) {
                gen_stmt(f);
            }
            return;
        case ND_RETURN:
            gen_return(n);
            return;
        case ND_BREAK:
        case ND_CONTINUE: {
            Loop* loop = loop_at(n->exit_depth > 0 ? n->exit_depth : 1);
            release_scopes(loop->scope);
            br(n->kind == ND_BREAK ? loop->brk : loop->cont);
            return;
        }
        case ND_ASSERT:
            if (debug_checks) {
                V holds = as_b(gen_cond(n->left_child));
                V failed = tmp('b');
                ln("%s = xor i1 %s, true", failed.s, holds.s);
                fail_if(failed, n, SPELL_ERR_ASSERT, NULL);
            }
            return;
        case ND_INPUT_CONSTRAINT:
            return; // 検査は debug で前端が足す assert が行う
        default:
            gen_expr_checked(n);
            return;
    }
}

// ---- 関数の出力 ----

static void emit_signature(Buf* b, Function* fn, bool names) {
    if (is_entry(fn)) {
        buf_puts(b, "i32 @main(i32 %argc, ptr %argv)");
        return;
    }
    char r = cur_ret; // 本体の ret と同じ型にする
    buf_printf(b, "%s ", r == 'v' ? "void" : kind_ty(r));
    fn_name(b, fn);
    buf_puts(b, "(");
    bool tuple_out = inline_return(fn);
    if (tuple_out) {
        buf_puts(b, "ptr %result");
    }
    for (int i = 0; i < fn->nparams; i++) {
        buf_printf(b, "%s%s", i || tuple_out ? ", " : "", kind_ty(param_kind(fn, i)));
        if (names) {
            buf_printf(b, " %%a%d", i);
        }
    }
    if (fn->is_lambda) {
        buf_printf(b, "%sptr %%closure", fn->nparams || tuple_out ? ", " : "");
    }
    buf_puts(b, ")");
}

// 通常関数の関数値には、捕捉環境引数を受け取る ABI アダプターを付ける。
static void emit_function_value_adapters(void) {
    for (int id = 0; id < fn_count; id++) {
        Function* fn = fn_table[id].fn;
        if (!fn_table[id].as_value || fn->is_lambda) continue;
        bool tuple_out = inline_return(fn);
        char ret = tuple_out ? 'v' : ret_kind(fn);
        const char* ir_ret = ret == 'v' ? "void" : kind_ty(ret);
        Buf args = {0};
        if (tuple_out) buf_puts(&args, "ptr %result");
        for (int i = 0; i < fn->nparams; i++) {
            buf_printf(&args, "%s%s %%a%d", args.n ? ", " : "", kind_ty(param_kind(fn, i)), i);
        }
        const char* operands = args.p ? args.p : "";
        buf_printf(&out_fns, "define internal %s @invoke%d(%s%sptr %%closure) {\n",
            ir_ret, id, operands, args.n ? ", " : "");
        buf_printf(&out_fns, "  %scall %s @f%d(%s)\n",
            ret == 'v' ? "" : "%ret = ", ir_ret, id, operands);
        buf_printf(&out_fns, "  ret %s%s\n}\n\n", ir_ret, ret == 'v' ? "" : " %ret");
        free(args.p);
    }
}

static void append_function_body(void) {
    if (prelude_call_in_body) {
        prelude_call_start += out_fns.n;
        prelude_call_in_body = false;
    }
    buf_putn(&out_fns, body_buf.p ? body_buf.p : "", body_buf.n);
}

// `a.sum(f)` の本体は呼び出し側へ必ず展開する。展開しないと、同じ型の呼び出しが
// 複数ある場合に f が要素ごとの間接呼び出しになる
static bool is_array_sum_fn_body(Function* fn) {
    if (!fn->from_prelude || !fn->klass || fn->nparams != 2) {
        return false;
    }
    Class* klass = fn->klass->origin ? fn->klass->origin : fn->klass;
    static const char* const names[] = {"sum", "__sum_int", "__sum_inf"};
    if (klass->len != 11 || memcmp(klass->name, "__array_ext", 11)) {
        return false;
    }
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if ((size_t)fn->len == strlen(names[i]) && !memcmp(fn->name, names[i], (size_t)fn->len)) {
            return true;
        }
    }
    return false;
}

static void finish_function(Function* fn, bool is_internal) {
    // 末尾に落ちたときの戻り
    if (!terminated) {
        release_locals(fn->drop_vars);
        pending_clear = (V){0};
        restore_location();
        if (cur_ret == 'v') {
            term("ret void");
        } else if (cur_ret == '4') {
            term("ret i32 0");
        } else if (cur_ret == 'p') {
            term("ret ptr null");
        } else {
            term("ret %s zeroinitializer", kind_ty(cur_ret));
        }
    }
    buf_puts(&out_fns, "define ");
    if (is_internal) {
        buf_puts(&out_fns, "internal ");
    }
    emit_signature(&out_fns, fn, true);
    // debug は現行の版と同じく、深い再帰をスタックあふれにする（末尾再帰をループにしない）
    buf_printf(&out_fns, "%s%s {\nL%d:\n", is_array_sum_fn_body(fn) ? " alwaysinline" : "",
        debug_checks ? " #8" : "", entry_label);
    emit_slot_allocas(&out_fns);
    buf_putn(&out_fns, entry_buf.p ? entry_buf.p : "", entry_buf.n);
    append_function_body();
    buf_puts(&out_fns, "}\n\n");
}

static bool name_is(const char* name, int len, const char* want) {
    return (size_t)len == strlen(want) && !memcmp(name, want, (size_t)len);
}

// debug では、空の Heap / Deque の操作を入口で検査し、専用のエラー関数（空配列の
// min / max / pop、Range.step の幅、不揃いな行）は本体の代わりに位置つきで止める。
// 本体を置き換えたときは真
static bool emit_empty_checks(Function* fn) {
    Class* klass = fn->klass;
    if (!klass) {
        static const struct { const char* name; SpellErrorKind kind; } errors[] = {
            {"__empty_array_min", SPELL_ERR_EMPTY_ARRAY_MIN},
            {"__empty_array_max", SPELL_ERR_EMPTY_ARRAY_MAX},
            {"__empty_array_pop", SPELL_ERR_EMPTY_ARRAY_POP},
            {"__range_step_error", SPELL_ERR_RANGE_STEP},
            {"__grid_ragged", SPELL_ERR_GRID_RAGGED},
        };
        for (size_t i = 0; i < sizeof(errors) / sizeof(errors[0]); i++) {
            if (name_is(fn->name, fn->len, errors[i].name)) {
                debug_error(fn->name_tok, errors[i].kind);
                return true;
            }
        }
        return false;
    }
    bool heap = class_has_lang(klass, "heap");
    bool deque = class_has_lang(klass, "deque");
    bool pop_front = name_is(fn->name, fn->len, "__pop_front__");
    bool checked = (heap && (pop_front || name_is(fn->name, fn->len, "peek")))
        || (deque && (pop_front || name_is(fn->name, fn->len, "__pop_back__")
            || name_is(fn->name, fn->len, "front") || name_is(fn->name, fn->len, "back")));
    if (!checked) {
        return false;
    }
    for (Field* field = klass->fields; field; field = field->next) {
        if (name_is(field->name, field->len, heap ? "_n" : "n")) {
            V self = load_place(slot_ptr(layout_param_offset(0), 'p'), 'p');
            V size = load_place(byte_addr(self, field->offset), 'i');
            V empty = compare("eq", size, v_const(0));
            int bad = new_id(), good = new_id();
            term("br i1 %s, label %%L%d, label %%L%d", empty.s, bad, good);
            emit_label(bad);
            debug_error(fn->name_tok, heap ? SPELL_ERR_EMPTY_HEAP : SPELL_ERR_EMPTY_DEQUE);
            emit_label(good);
            break;
        }
    }
    return false;
}

// 関数型の引数のコードポインタを入口で1回だけ読む。呼び出し先が環境を
// 書き換えうると LLVM が見なすと毎回読み直し、直接呼び出しにできないため。
// 呼ばれない引数が空でも落ちないよう、空なら空のコードポインタを読む
static void load_param_code(int i) {
    static bool defined;
    if (!defined) {
        defined = true;
        buf_puts(&out_globals, "@spell_no_function = private constant ptr null\n");
    }
    buf_printf(&entry_buf,
        "  %%nofn%d = icmp eq ptr %%a%d, null\n"
        "  %%fnval%d = select i1 %%nofn%d, ptr @spell_no_function, ptr %%a%d\n"
        "  %%code%d = load ptr, ptr %%fnval%d\n", i, i, i, i, i, i, i);
}

// prelude の [int].sort か
static bool is_int_array_sort(Function* fn) {
    Class* klass = fn->klass;
    return fn->from_prelude && klass && klass->type && klass->type->kind == TY_ARRAY
        && klass->type->elem && klass->type->elem->kind == TY_INT
        && fn->nparams == 1 && name_is(fn->name, fn->len, "sort");
}

static bool is_int_key_order(Function* fn) {
    Type* keys = fn->param_types[0];
    return fn->from_prelude && !fn->klass && fn->nparams == 1
        && name_is(fn->name, fn->len, "__array_key_order")
        && keys && keys->kind == TY_ARRAY && keys->elem && keys->elem->kind == TY_INT;
}

// プロセスの入口の準備: argv の保存、ランタイムの初期化、トップレベルの初期化
static void emit_entry_setup(void) {
    ln("store i32 %%argc, ptr @spell_program_argc");
    ln("store ptr %%argv, ptr @spell_program_argv");
    ln("call void @spell_malloc_init()");
    if (run_location) {
        ln("call void @spell_map_location()");
    }
    if (count_tuple_allocs) {
        ln("call void @spell_tuple_count_start(ptr @tuple_counts)");
    }
}

// prelude の初期化 → 利用者の初期化
static void emit_entry_inits(void) {
    const char* inits[] = {"__spell_prelude_init", "__spell_init"};
    for (int i = 0; i < 2; i++) {
        for (Function* f = prog_head; f; f = f->next) {
            if (!f->klass && (size_t)f->len == strlen(inits[i])
                    && !memcmp(f->name, inits[i], (size_t)f->len)) {
                Buf nm = {0};
                fn_name(&nm, f);
                size_t start = body_buf.n;
                ln("call void %s()", nm.p);
                if (is_prelude_init(f)) {
                    // 必要な初期化が分かるのは到達関数を出力した後
                    prelude_call_start = start;
                    prelude_call_size = body_buf.n - start;
                    prelude_call_in_body = true;
                }
                free(nm.p);
                break;
            }
        }
    }
}

// main を呼ぶプログラムの @main。本体の戻り値が整数なら終了コードにする
static void emit_entry_wrapper(Function* fn) {
    fn_begin(NULL);
    cur_ret = '4';
    emit_entry_setup();
    emit_entry_inits();
    V args[MAX_PARAMS];
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        args[i] = v_zero(param_kind(fn, i));
    }
    V result = call_function(NULL, fn, args, fn->nparams);
    if (ret_kind(fn) == 'i') {
        V value = as_i(result), code = tmp('i');
        ln("%s = trunc i64 %s to i32", code.s, value.s);
        term("ret i32 %s", code.s);
    } else {
        term("ret i32 0");
    }
    buf_printf(&out_fns, "define i32 @main(i32 %%argc, ptr %%argv) {\nL%d:\n", entry_label);
    buf_putn(&out_fns, entry_buf.p ? entry_buf.p : "", entry_buf.n);
    append_function_body();
    buf_puts(&out_fns, "}\n\n");
}

static void emit_function(Function* fn) {
    // 書き換えを調べていない関数があると、値で持つ判定が誤りうる
    if (!unbox_visited(fn)) {
        unsupported("値クラスの解析が届いていない関数 %.*s", fn->len, fn->name);
    }
    fn_begin(fn);
    // --debug と実行モードは速度を問わないので、補正をそのまま残す
    if (!debug_checks) {
        nonneg_analyze(fn);
    }
    cur_ret = is_entry(fn) ? '4' : inline_return(fn) || is_fn_named(fn, "__spell_init") ? 'v' : ret_kind(fn);
    for (InlineLocal* local = fn->inline_locals; local; local = local->next) {
        buf_printf(&entry_buf, "  %%tuple%d = alloca [%d x i64], align 8\n", local->slot_offset,
            local->type->count);
        if (local->slot_offset > layout_param_area_bytes(fn->nparams)) {
            V place = slot_ptr(local->slot_offset, 'p');
            buf_printf(&entry_buf, "  store [%d x i64] zeroinitializer, ptr %%tuple%d\n",
                local->type->count, local->slot_offset);
            buf_printf(&entry_buf, "  store ptr %%tuple%d, ptr %s\n", local->slot_offset, place.s);
        }
    }
    if (fn->local_def_self_offset) {
        V place = slot_ptr(fn->local_def_self_offset, 'p');
        buf_printf(&entry_buf, "  store ptr %%closure, ptr %s\n", place.s);
    }
    // 引数をスロットへ
    if (!is_entry(fn)) {
        for (int i = 0; i < fn->nparams; i++) {
            char k = param_kind(fn, i);
            V sp = slot_ptr(layout_param_offset(i), k);
            Slot* s = find_slot(layout_param_offset(i));
            s->holds_wide = k == '2';
            char sk = s->kind;
            char name[16];
            snprintf(name, sizeof(name), "%%a%d", i);
            V a = {.t = k};
            strcpy(a.s, name);
            // 引数は直接 entry に書く
            (void)sp;
            buf_printf(&entry_buf, "  store %s %s, ptr %%s%d\n", kind_ty(sk), a.s, s->offset);
        }
        for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
            if (fn->llvm_stable_fn_params >> i & 1) {
                load_param_code(i);
            }
        }
    }
    if (debug_checks && fn->from_prelude && emit_empty_checks(fn)) {
        finish_function(fn, true);
        return;
    }
    if (is_entry(fn)) {
        emit_entry_setup();
    }
    if (debug_checks && !fn->from_prelude) {
        save_location();
    }
    // 実行モードは関数の定義行も書く（利用者の main は除く）
    if (run_location && (fn->from_prelude || !function_is_main(fn))) {
        emit_location(fn->name_tok);
    }
    if (is_entry(fn)) {
        emit_entry_inits();
    }
    // 引数の束縛コピー: 借用でも暗黙借用でもない配列引数は、呼び出し側と
    // 独立な複製をスロットへ戻してから本体に入る（メソッドの self は借用）
    for (int i = fn->klass ? 1 : 0; i < fn->nparams && !is_entry(fn); i++) {
        if (fn->param_borrow[i] != BORROW_NONE || (fn->implicit_ro_params & (1ULL << i))) {
            continue;
        }
        Type* pt = fn->param_types[i];
        if (!pt || (pt->kind != TY_ARRAY && pt->kind != TY_TUPLE && !type_is_owned_class(pt))
                || unbox_type(pt)) {
            continue;
        }
        V sp = slot_ptr(layout_param_offset(i), 'p');
        V value = load_place(sp, 'p');
        Node parameter = {.kind = ND_LVAR, .offset = layout_param_offset(i)};
        V copy = inline_local(&parameter);
        if (is_inline_tuple(pt) && strcmp(copy.s, "null")) {
            record_move(copy, value, layout_tuple_record_bytes(pt));
        } else {
            copy = copy_value_as(value, pt, TUPLE_ALLOC_PARAM_COPY);
        }
        store_place(sp, 'p', copy);
    }
    if (is_int_array_sort(fn)) {
        // 値の列だけから結果が決まるので、本体の比較ソートを基数ソートに置き換える
        rt_call('v', "spell_int_sort", "p", load_place(slot_ptr(layout_param_offset(0), 'p'), 'p'));
        finish_function(fn, true);
        return;
    }
    if (is_int_key_order(fn)) {
        V keys = load_place(slot_ptr(layout_param_offset(0), 'p'), 'p');
        V order = rt_call('p', "spell_int_key_order", "p", keys);
        term("ret ptr %s", order.s);
        finish_function(fn, true);
        return;
    }
    for (Node* s = fn->body; s; s = s->next) {
        gen_stmt(s);
    }
    finish_function(fn, !is_entry(fn));
}

// 呼ばれた関数を順に出力する。出力中に新しい関数が増えたら続ける
static void drain_queue(void) {
    while (fn_done < fn_count) {
        Function* fn = fn_table[fn_done++].fn;
        if (is_prelude_init(fn)) {
            continue; // 最後にまとめて出す
        }
        if (fn->tparam_count > 0 || (fn->klass && fn->klass->tparam_count > 0)) {
            unsupported("ジェネリックな関数 %.*s", fn->len, fn->name);
        }
        emit_function(fn);
    }
}

// ---- prelude の初期化（使われているグローバルの代入だけを残す） ----

static void emit_prelude_init(Function* init) {
    Node* body = init->body && init->body->kind == ND_BLOCK ? init->body->body : init->body;
    int count = 0;
    for (Node* s = body; s; s = s->next) {
        count++;
    }
    bool* include = calloc((size_t)count + 1, sizeof(bool));
    bool changed = true;
    while (changed) {
        changed = false;
        int i = 0;
        for (Node* s = body; s; s = s->next, i++) {
            if (include[i]) {
                continue;
            }
            bool wanted = true;
            if (s->kind == ND_ASSIGN && s->left_child->kind == ND_GVAR) {
                wanted = gvar_known(s->left_child);
            }
            if (!wanted) {
                continue;
            }
            // 試し出力で、この文が使う関数とグローバルを集める
            fn_begin(init);
            cur_ret = 'v';
            gen_stmt(s);
            include[i] = true;
            changed = true;
        }
        drain_queue();
    }
    fn_begin(init);
    cur_ret = 'v';
    V ready = tmp('b');
    ln("%s = load i1, ptr @prelude_initialized", ready.s);
    int done = new_id(), start = new_id();
    term("br i1 %s, label %%L%d, label %%L%d", ready.s, done, start);
    emit_label(done);
    term("ret void");
    emit_label(start);
    ln("store i1 true, ptr @prelude_initialized");
    size_t init_start = body_buf.n;
    int i = 0;
    for (Node* s = body; s; s = s->next, i++) {
        if (include[i]) {
            gen_stmt(s);
        }
    }
    free(include);
    if (entry_buf.n == 0 && !strcmp(body_buf.p + init_start, "  ret void\n")
            && !prelude_called_directly && !fn_table[fn_id(init)].as_value) {
        if (prelude_call_size) {
            size_t end = prelude_call_start + prelude_call_size;
            memmove(out_fns.p + prelude_call_start, out_fns.p + end, out_fns.n - end + 1);
            out_fns.n -= prelude_call_size;
        }
        return;
    }
    buf_puts(&out_globals, "@prelude_initialized = internal global i1 false\n");
    finish_function(init, true);
}

// ---- ランタイムの連結 ----
//
// runtime.ll（clang -O1 -S -emit-llvm の出力）を行単位で読み、到達した定義だけを出力へ足す。
// 属性グループ・メタデータ・target triple は捨て、関数は internal にする。
// target datalayout はモジュールの先頭に写す

typedef struct {
    char* name;
    char* text;
    bool included;
} RtItem;

static char* read_file(const char* path, size_t* len) {
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return NULL;
    }
    fseek(fp, 0, SEEK_END);
    long size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    char* data = malloc((size_t)size + 1);
    if (fread(data, 1, (size_t)size, fp) != (size_t)size) {
        free(data);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    data[size] = 0;
    *len = (size_t)size;
    return data;
}

static bool is_ident_char(char c) {
    return isalnum((unsigned char)c) || c == '_' || c == '.' || c == '$';
}

// 行から属性参照（" #数字"）とメタデータ付与（", !名前 !数字"）を取り除いて out へ足す
static void append_cleaned_line(Buf* out, const char* line, size_t len, bool noreturn_fn) {
    Buf tmpb = {0};
    for (size_t i = 0; i < len;) {
        if (line[i] == ' ' && i + 1 < len && line[i + 1] == '#' && i + 2 < len && isdigit((unsigned char)line[i + 2])) {
            i += 2;
            while (i < len && isdigit((unsigned char)line[i])) {
                i++;
            }
            continue;
        }
        if (line[i] == ',' && i + 3 < len && line[i + 1] == ' ' && line[i + 2] == '!') {
            size_t j = i + 3;
            while (j < len && (isalnum((unsigned char)line[j]) || line[j] == '.' || line[j] == '_')) {
                j++;
            }
            if (j + 1 < len && line[j] == ' ' && line[j + 1] == '!') {
                j += 2;
                while (j < len && isdigit((unsigned char)line[j])) {
                    j++;
                }
                i = j;
                continue;
            }
        }
        buf_putn(&tmpb, line + i, 1);
        i++;
    }
    if (!tmpb.p) {
        return;
    }
    if (!strncmp(tmpb.p, "define ", 7)) {
        buf_puts(out, "define internal ");
        char* rest = tmpb.p + 7;
        // static 関数は元から internal。二重に付けない
        if (!strncmp(rest, "internal ", 9)) {
            rest += 9;
        }
        if (!strncmp(rest, "dso_local ", 10)) {
            rest += 10;
        }
        if (noreturn_fn) {
            char* brace = strrchr(rest, '{');
            if (brace) {
                buf_putn(out, rest, (size_t)(brace - rest));
                buf_puts(out, "#9 {");
                buf_puts(out, brace + 1);
                free(tmpb.p);
                return;
            }
        }
        buf_puts(out, rest);
    } else if (noreturn_fn && !strncmp(tmpb.p, "declare ", 8)) {
        buf_puts(out, tmpb.p);
        buf_puts(out, " #9");
    } else {
        buf_puts(out, tmpb.p);
    }
    free(tmpb.p);
}

static char* name_after_at(const char* line, size_t len) {
    const char* at = memchr(line, '@', len);
    if (!at) {
        return NULL;
    }
    const char* e = at + 1;
    while (e < line + len && is_ident_char(*e)) {
        e++;
    }
    return strndup(at + 1, (size_t)(e - at - 1));
}

static bool name_is_noreturn(const char* name) {
    size_t n = strlen(name);
    return (n > 6 && !strcmp(name + n - 6, "_error")) || (n > 5 && !strcmp(name + n - 5, "_exit"))
        || !strcmp(name, "exit") || !strcmp(name, "_exit");
}

typedef struct {
    RtItem* items;
    int n, cap;
    Buf types;
    Buf layout;
} RtTable;

static void rt_table_add(RtTable* t, char* name, char* text) {
    if (t->n == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 64;
        t->items = realloc(t->items, sizeof(RtItem) * (size_t)t->cap);
    }
    t->items[t->n++] = (RtItem){name, text, false};
}

static void parse_runtime(RtTable* table, const char* src) {
    const char* p = src;
    while (*p) {
        const char* eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (!strncmp(p, "define ", 7)) {
            char* name = name_after_at(p, len);
            Buf item = {0};
            bool nr = name && name_is_noreturn(name);
            for (;;) {
                append_cleaned_line(&item, p, len, nr && item.n == 0);
                buf_puts(&item, "\n");
                bool end = len == 1 && p[0] == '}';
                p += len + (eol ? 1 : 0);
                if (end || !eol) {
                    break;
                }
                eol = strchr(p, '\n');
                len = eol ? (size_t)(eol - p) : strlen(p);
            }
            rt_table_add(table, name, item.p);
            continue;
        }
        if (!strncmp(p, "target datalayout ", 18)) {
            buf_putn(&table->layout, p, len);
            buf_puts(&table->layout, "\n");
        } else if (!strncmp(p, "declare ", 8)) {
            char* name = name_after_at(p, len);
            Buf item = {0};
            append_cleaned_line(&item, p, len, name && name_is_noreturn(name));
            buf_puts(&item, "\n");
            rt_table_add(table, name, item.p);
        } else if (p[0] == '%') {
            buf_putn(&table->types, p, len);
            buf_puts(&table->types, "\n");
        } else if (p[0] == '@') {
            char* name = name_after_at(p, len);
            if (name && (!strcmp(name, "spell_rangesum_enabled")
                    || !strcmp(name, "spell_program_argc") || !strcmp(name, "spell_program_argv")
                    || !strcmp(name, "spell_location") || !strcmp(name, "spell_user_file"))) {
                free(name);
                p += len + (eol ? 1 : 0);
                continue;
            }
            Buf item = {0};
            append_cleaned_line(&item, p, len, false);
            buf_puts(&item, "\n");
            rt_table_add(table, name, item.p);
        }
        p += len + (eol ? 1 : 0);
    }
}

static RtItem* rt_find(RtTable* t, const char* name, size_t len) {
    for (int i = 0; i < t->n; i++) {
        if (t->items[i].name && strlen(t->items[i].name) == len && !memcmp(t->items[i].name, name, len)) {
            return &t->items[i];
        }
    }
    return NULL;
}

// text 中の @名前 を引いて、ランタイムの項目を取り込む（再帰的に）
static void rt_include_refs(RtTable* t, const char* text) {
    for (const char* p = text; (p = strchr(p, '@')); p++) {
        const char* e = p + 1;
        while (*e && is_ident_char(*e)) {
            e++;
        }
        RtItem* it = rt_find(t, p + 1, (size_t)(e - p - 1));
        if (!it) {
            const ExternInfo* external = find_spell_extern(p + 1, (int)(e - p - 1));
            if (external) {
                Buf declaration = {0};
                buf_printf(&declaration, "declare %s @%s(", kind_ty(external->abi_ret), external->name);
                for (int i = 0; i < external->nparams; i++) {
                    buf_printf(&declaration, "%s%s", i ? ", " : "", kind_ty(external->abi_params[i]));
                }
                buf_puts(&declaration, ")\n");
                rt_table_add(t, strdup(external->name), declaration.p);
                it = &t->items[t->n - 1];
            }
        }
        if (it && !it->included) {
            it->included = true;
            rt_include_refs(t, it->text);
        }
    }
}

static void runtime_path(char* buf, long size) {
    spell_prelude_path(buf, size);
    strcpy(strrchr(buf, '/') + 1, "runtime.ll");
}

// 戻り値は runtime.ll の target datalayout の行（呼び出し側が解放する）
static char* append_runtime(Buf* out, const char* user_text) {
    char path[4096];
    runtime_path(path, sizeof(path));
    size_t len;
    char* src = read_file(path, &len);
    if (!src) {
        error_plain("LLVM ランタイム %s を読めません（clang を PATH に入れて make し直すか、--backend=asm を指定してください）", path);
    }
    RtTable table = {0};
    parse_runtime(&table, src);
    // 出力器から直接呼ぶ組み込みも、ランタイムと同様に参照された宣言だけを出す
    static const struct {
        const char* name;
        const char* declaration;
    } intrinsics[] = {
        {"llvm.ctpop.i64", "declare i64 @llvm.ctpop.i64(i64)\n"},
        {"llvm.cttz.i64", "declare i64 @llvm.cttz.i64(i64, i1 immarg)\n"},
        {"llvm.sadd.with.overflow.i64", "declare { i64, i1 } @llvm.sadd.with.overflow.i64(i64, i64)\n"},
        {"llvm.ssub.with.overflow.i64", "declare { i64, i1 } @llvm.ssub.with.overflow.i64(i64, i64)\n"},
        {"llvm.smul.with.overflow.i64", "declare { i64, i1 } @llvm.smul.with.overflow.i64(i64, i64)\n"},
    };
    for (size_t i = 0; i < sizeof(intrinsics) / sizeof(intrinsics[0]); i++) {
        const char* name = intrinsics[i].name;
        if (!rt_find(&table, name, strlen(name))) {
            rt_table_add(&table, strdup(name), strdup(intrinsics[i].declaration));
        }
    }
    rt_include_refs(&table, user_text);
    buf_puts(out, "\n; ---- runtime ----\n");
    if (table.types.n) {
        buf_putn(out, table.types.p, table.types.n);
    }
    // 宣言・定数を先に、定義を後に
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < table.n; i++) {
            RtItem* it = &table.items[i];
            if (!it->included) {
                continue;
            }
            bool is_define = !strncmp(it->text, "define ", 7);
            if ((pass == 0) == is_define) {
                continue;
            }
            buf_puts(out, it->text);
            if (is_define) {
                buf_puts(out, "\n");
            }
        }
    }
    buf_puts(out, "attributes #9 = { noreturn cold nounwind }\n");
    if (debug_checks) {
        buf_puts(out, "attributes #8 = { \"disable-tail-calls\"=\"true\" }\n");
    }
    for (int i = 0; i < table.n; i++) {
        free(table.items[i].name);
        free(table.items[i].text);
    }
    free(table.items);
    free(table.types.p);
    free(src);
    return table.layout.p;
}

// ---- 入口 ----

// 提出時に元の spell を残す
void llvm_write_source_comment(FILE* out, const char* source_text) {
    fputs("; ---- spell source ----\n", out);
    const char* p = source_text;
    while (*p) {
        const char* eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        fputs("; ", out);
        fwrite(p, 1, len, out);
        fputc('\n', out);
        p += len + (eol ? 1 : 0);
    }
    fputs("; ----------------------\n\n", out);
}

// source_text があれば、コメントにして先頭に付ける
void codegen_llvm(Function* prog, FILE* out, const char* source_text) {
    debug_checks = spell_debug_mode;
    run_location = spell_run_mode;
    prog_head = prog;
    count_tuple_allocs = getenv("SPELL_COUNT_TUPLE_ALLOCS") != NULL;
    zero_lit = register_str_lit("0", 1);
    Function* main_fn = NULL;
    Function* init_fn = NULL;
    for (Function* fn = prog; fn; fn = fn->next) {
        if (function_is_main(fn)) {
            main_fn = fn;
        }
        if (is_prelude_init(fn)) {
            init_fn = fn;
        }
    }
    if (!main_fn) {
        error_plain("main 関数がありません");
    }
    str_char_fusion_init(prog, init_fn && init_fn->body->kind == ND_BLOCK ? init_fn->body : NULL);
    // --debug と実行モードは、呼び出しも環境の確保も元のままにする
    // （捕捉の借用と解放は、漏れを防ぐためにどちらでも行う）
    closures_analyze(prog, !debug_checks);
    unbox_analyze(prog, main_fn, init_fn, find_plain_function(prog, "__spell_init", 12));
    main_reentrant = program_uses_main(prog);
    fn_id(main_fn);
    if (init_fn) {
        fn_id(init_fn);
    }
    drain_queue();
    if (main_reentrant) {
        emit_entry_wrapper(main_fn);
        drain_queue();
    }
    if (init_fn) {
        emit_prelude_init(init_fn);
    }
    drain_queue();

    emit_function_value_adapters();
    emit_value_helpers();
    if (debug_checks) {
        define_string(&out_globals, "spell_user_file", src_name ? src_name : "");
        buf_puts(&out_globals, "@spell_location_buf = internal global [2 x i32] zeroinitializer\n"
            "@spell_location = internal global ptr @spell_location_buf\n"
            "@spell_user_line = internal alias i32, "
            "getelementptr inbounds (i8, ptr @spell_location_buf, i64 4)\n");
    } else {
        // 配列の確保の失敗が読む。提出モードは実行位置を持たない
        buf_puts(&out_globals, "@spell_user_file = internal constant [1 x i8] zeroinitializer\n"
            "@spell_location = internal global ptr null\n");
    }
    buf_printf(&out_globals, "@spell_rangesum_enabled = internal constant i8 %d\n",
        layout_rangesum_cache_active() ? 1 : 0);
    buf_puts(&out_globals, "@spell_program_argc = internal global i32 0\n"
        "@spell_program_argv = internal global ptr null\n");
    if (count_tuple_allocs) {
        buf_printf(&out_globals, "@tuple_counts = internal global [%d x i64] zeroinitializer\n"
            "@tuple_category = internal global i64 %d\n",
            TUPLE_ALLOC_CATEGORY_COUNT, TUPLE_ALLOC_OTHER_COPY);
    }
    Buf module = {0};
    buf_putn(&module, out_globals.p ? out_globals.p : "", out_globals.n);
    buf_puts(&module, "\n");
    buf_putn(&module, out_fns.p ? out_fns.p : "", out_fns.n);
    char* layout = append_runtime(&module, module.p);
    // ソースのコメントは別に書く（中の @名前 でランタイムを引かない）
    if (source_text) {
        llvm_write_source_comment(out, source_text);
    }
    // datalayout が無いと、align を書かない i64 の読み書きが 4 バイト整列と解釈される
    if (layout) {
        fputs(layout, out);
        free(layout);
    }
    fwrite(module.p, 1, module.n, out);
    free(module.p);
}
