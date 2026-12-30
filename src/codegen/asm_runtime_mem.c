#include "codegen_internal.h"

// ---- 値セマンティクス（複製・解放・タプル確保統計）ランタイムヘルパ ----

static int rt_used_copy_array;
static int rt_used_pins;
static int rt_used_free_array;
static int rt_used_arena_alloc;

typedef struct FreeInstClass FreeInstClass;
struct FreeInstClass {
    Class* klass;
    FreeInstClass* next;
};
static FreeInstClass* rt_free_inst_classes;

typedef struct TupleHelper TupleHelper;
struct TupleHelper {
    Type* type;
    int id;
    bool copy_emitted;
    bool free_emitted;
    TupleHelper* next;
};
static TupleHelper* rt_tuple_helpers;
static int rt_tuple_helper_count;

typedef struct ArrayHelper ArrayHelper;
struct ArrayHelper {
    Type* type;
    int id;
    bool copy_emitted;
    bool free_emitted;
    ArrayHelper* next;
};
static ArrayHelper* rt_array_helpers;
static int rt_array_helper_count;

typedef struct VClassHelper VClassHelper;
struct VClassHelper {
    Class* klass;
    int id;
    bool copy_emitted;
    bool free_emitted;
    VClassHelper* next;
};
static VClassHelper* rt_vclass_helpers;
static int rt_vclass_helper_count;

void asm_rt_mem_reset(void) {
    rt_used_copy_array = 0;
    rt_used_pins = 0;
    rt_used_free_array = 0;
    rt_used_arena_alloc = 0;
    rt_free_inst_classes = NULL;
    rt_tuple_helpers = NULL;
    rt_tuple_helper_count = 0;
    rt_array_helpers = NULL;
    rt_array_helper_count = 0;
    rt_vclass_helpers = NULL;
    rt_vclass_helper_count = 0;
}

void asm_rt_mark_pins(void) {
    rt_used_pins = 1;
}

void asm_rt_mark_copy_array(void) {
    rt_used_copy_array = 1;
}

void asm_rt_mark_free_array(void) {
    rt_used_free_array = 1;
}

void asm_rt_mark_arena_alloc(void) {
    rt_used_arena_alloc = 1;
}

bool asm_rt_used_arena_alloc(void) {
    return rt_used_arena_alloc != 0;
}

static void emit_tuple_copy_category(int category) {
    if (!cg_tuple_alloc_count_enabled()) {
        return;
    }
    printf("mov qword ptr [rip + __spell_tuple_alloc_category], %d\n", category);
}

// 型の最も内側の要素のバイト幅（1: char/bool/u8, 4: i32, 0: 8バイト標準）。
static int type_leaf_is_char(Type* t) {
    while (t && t->kind == TY_ARRAY) {
        t = t->elem;
    }
    if (!t) return 0;
    int s = layout_array_elem_stride_bytes(t);
    return (s == 1 || s == 4) ? s : 0;
}

// 配列型の要素連鎖にタプルまたは value class が現れるか
static bool array_type_has_tuple(Type* t) {
    for (; t && t->kind == TY_ARRAY; t = t->elem) {
        if (t->elem && (t->elem->kind == TY_TUPLE || type_is_owned_class(t->elem))) {
            return true;
        }
    }
    return false;
}

// rdi に入っている配列値を、深さ depth で解放するヘルパ呼び出し
void emit_free_array_call(int depth) {
    printf("mov rsi, %d\n", depth);
    cg_emit_rt_call("__rt_spell_free_array");
    rt_used_free_array = 1;
}

// ---- クラスインスタンスの解放 ----
// クラスごとの解放ヘルパ __rt_spell_free_<Class> への呼び出し。
// 使われたクラスを集めておき、エピローグでヘルパ本体を出す
void emit_free_inst_call(Class* klass) {
    if (klass->is_enum || klass->is_value) {
        emit_free_vclass_call(klass->type);
        return;
    }
    bool found = false;
    for (FreeInstClass* f = rt_free_inst_classes; f; f = f->next) {
        if (f->klass == klass) {
            found = true;
            break;
        }
    }
    if (!found) {
        FreeInstClass* f = calloc(1, sizeof(FreeInstClass));
        f->klass = klass;
        f->next = rt_free_inst_classes;
        rt_free_inst_classes = f;
    }
    // 宛先は自前のランタイムヘルパ（非可変長）なので AL は出さない
    bool adjusted = cg_emit_call_pre(false);
    printf("call __rt_spell_free_");
    cg_print_klass_label(klass);
    printf("\n");
    cg_emit_call_post(adjusted);
}

// ---- タプルのコピー・解放ヘルパ ----
static int tuple_helper_id(Type* t) {
    for (TupleHelper* h = rt_tuple_helpers; h; h = h->next) {
        if (type_strict_equals(h->type, t)) {
            return h->id;
        }
    }
    TupleHelper* h = calloc(1, sizeof(TupleHelper));
    h->type = t;
    h->id = rt_tuple_helper_count++;
    h->next = rt_tuple_helpers;
    rt_tuple_helpers = h;
    return h->id;
}

static void emit_rt_indexed_call(const char* prefix, int id) {
    bool adjusted = cg_emit_call_pre(false);
    printf("call %s_%d\n", prefix, id);
    cg_emit_call_post(adjusted);
}

// rdi のタプル値を複製するヘルパへの呼び出し（結果は rax）
void emit_copy_tuple_call(Type* t, int category) {
    int id = tuple_helper_id(t);
    emit_tuple_copy_category(category);
    emit_rt_indexed_call("__rt_spell_copy_tuple", id);
    // 分類は1回の複製だけに効かせる。分類指定のない将来の経路が
    // 直前の分類を引き継がず other_copy に落ちるようにする
    emit_tuple_copy_category(TUPLE_ALLOC_OTHER_COPY);
}

// rdi のタプル値を解放するヘルパへの呼び出し
void emit_free_tuple_call(Type* t) {
    emit_rt_indexed_call("__rt_spell_free_tuple", tuple_helper_id(t));
}

// ---- 要素の連鎖にタプルを含む配列のコピー・解放 ----
static int vclass_helper_id(Class* klass) {
    for (VClassHelper* h = rt_vclass_helpers; h; h = h->next) {
        if (h->klass == klass) {
            return h->id;
        }
    }
    VClassHelper* h = calloc(1, sizeof(VClassHelper));
    h->klass = klass;
    h->id = rt_vclass_helper_count++;
    h->next = rt_vclass_helpers;
    rt_vclass_helpers = h;
    return h->id;
}

// rdi の str を共有する（結果は rax）。未初期化の格納先は 0 のまま通す
static void emit_str_retain(void) {
    int absent = cg_new_label();
    printf("mov rax, rdi\n");
    printf("test rax, rax\n");
    printf("je .L%d\n", absent);
    if (spell_debug_mode) {
        // 解放済みの str を共有し直した
        int live = cg_new_label();
        printf("cmp qword ptr [rax+%d], 0\n", STR_COUNT_OFFSET);
        printf("jg .L%d\n", live);
        printf("ud2\n");
        printf(".L%d:\n", live);
    }
    printf("inc qword ptr [rax+%d]\n", STR_COUNT_OFFSET);
    printf(".L%d:\n", absent);
}

void emit_copy_vclass_call(Type* t) {
    if (is_str_type(t)) {
        emit_str_retain();
        return;
    }
    emit_rt_indexed_call("__rt_spell_copy_vclass", vclass_helper_id(layout_class(t)));
}

void emit_free_vclass_call(Type* t) {
    if (is_str_type(t)) {
        asm_emit_str_release();
        return;
    }
    emit_rt_indexed_call("__rt_spell_free_vclass", vclass_helper_id(layout_class(t)));
}

static int array_helper_id(Type* t) {
    for (ArrayHelper* h = rt_array_helpers; h; h = h->next) {
        if (type_strict_equals(h->type, t)) {
            return h->id;
        }
    }
    ArrayHelper* h = calloc(1, sizeof(ArrayHelper));
    h->type = t;
    h->id = rt_array_helper_count++;
    h->next = rt_array_helpers;
    rt_array_helpers = h;
    return h->id;
}

static void emit_copy_atuple_call(Type* t) {
    emit_rt_indexed_call("__rt_spell_copy_atuple", array_helper_id(t));
}

static void emit_free_atuple_call(Type* t) {
    emit_rt_indexed_call("__rt_spell_free_atuple", array_helper_id(t));
}

// rdi に入っている配列値（型 t）の構造複製の呼び出し。要素連鎖に
// タプルを含む型は型ごとのヘルパ、それ以外は従来の深さ規約の
// __rt_spell_copy_array（生成形は従来と同一）
void emit_copy_array_typed_call(Type* t) {
    if (t && t->kind == TY_ARRAY && array_type_has_tuple(t)) {
        emit_copy_atuple_call(t);
    } else {
        printf("mov rsi, %d\n", copy_depth(t));
        printf("mov rdx, %d\n", type_leaf_is_char(t));
        cg_emit_rt_call("__rt_spell_copy_array");
        rt_used_copy_array = 1;
    }
}

// 値の解放呼び出し: タプル型ならタプル用ヘルパ、要素連鎖にタプルを
// 含む配列なら配列用ヘルパ、それ以外は従来の配列解放（深さ
// depth）。ドロップの各地点は、解放する値の型を持っているため、
// ここで振り分ける
void emit_free_value_call(Type* t, int depth) {
    if (t && is_str_type(t)) {
        asm_emit_str_release();
    } else if (t && t->kind == TY_TUPLE) {
        emit_free_tuple_call(t);
    } else if (t && t->kind == TY_ARRAY && array_type_has_tuple(t)) {
        emit_free_atuple_call(t);
    } else if (type_is_owned_class(t)) {
        emit_free_inst_call(layout_class(t));
    } else {
        emit_free_array_call(depth);
    }
}

// rbx のレコードから r12 のゼロ初期化済みレコードへ転送する。
// コピー元はスロットを辿り、コピー先は自分の子領域を指す。
void emit_copy_tuple_components(Type* type, int dst, bool deep) {
    for (int i = 0; i < type->count; i++) {
        Type* elem = type->elems[i];
        int slot = layout_tuple_component_offset(i);
        if (elem->kind == TY_TUPLE) {
            int child = dst + layout_tuple_payload_offset(type, i);
            int absent = cg_new_label();
            printf("mov rax, [rbx + %d]\n", slot);
            printf("test rax, rax\n");
            printf("je .L%d\n", absent);
            printf("lea rcx, [r12 + %d]\n", child);
            printf("mov [r12 + %d], rcx\n", dst + slot);
            if (type_inline_eligible(elem)) {
                cg_emit_copy_tuple_words("rcx", "rax", elem->count, "rdx");
            } else {
                cg_emit_push("rbx");
                printf("mov rbx, rax\n");
                emit_copy_tuple_components(elem, child, deep);
                cg_emit_pop("rbx");
            }
            printf(".L%d:\n", absent);
        } else {
            if (deep && elem->kind == TY_ARRAY) {
                printf("mov rdi, [rbx + %d]\n", slot);
                emit_copy_array_typed_call(elem);
            } else if (deep && type_is_owned_class(elem)) {
                printf("mov rdi, [rbx + %d]\n", slot);
                emit_copy_vclass_call(elem);
            } else {
                printf("mov rax, [rbx + %d]\n", slot);
            }
            printf("mov [r12 + %d], rax\n", dst + slot);
        }
    }
}

// ---- 複製・解放ランタイムヘルパ本体 ----

// 配列ブロックの構造複製: rdi = 要素0の位置、
// rsi = 内側の配列をあと何段複製するか、rdx = 最も内側の要素が
// char かどうかの葉フラグ。新しいブロック
// （cap = len）を malloc して要素を写し、深さが残っていれば
// 要素の配列も再帰的に複製する。[fill; n] でリテラルな fill を
// 各スロットへ独立に入れるために使う。深さ 0 で葉が char の
// ときは要素が1バイトずつなので、確保サイズとコピーがバイト単位
// になる（[char] の複製）
static void emit_rt_copy_array(void) {
    int header = layout_array_header_bytes();
    int word = layout_word_bytes();
    printf("__rt_spell_copy_array:\n");
    printf("test rsi, rsi\n");
    printf("jnz .Lrt_copy_nested\n");
    // 1次元配列の高速経路（rsi == 0）: 3レジスタ退避のみ・rbp不要
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("mov rbx, rdi\n");
    printf("mov r12, [rdi-%d]\n", word);
    printf("mov r13, r12\n");
    printf("cmp rdx, 1\n");
    printf("je .Lrt_cf_alloc\n");
    printf("lea r13, [r12*4]\n");
    printf("cmp rdx, 4\n");
    printf("je .Lrt_cf_alloc\n");
    printf("lea r13, [r12*%d]\n", word);
    printf(".Lrt_cf_alloc:\n");
    printf("lea rdi, [r13+%d]\n", header);
    printf("call malloc\n");
    asm_emit_array_alloc_check("r12");
    emit_array_header_init("rax", "r12", "r12");
    printf("lea rdi, [rax+%d]\n", header);
    printf("test r13, r13\n");
    printf("jz .Lrt_cf_zero\n");
    printf("mov rsi, rbx\n");
    printf("mov rdx, r13\n");
    printf("call memcpy\n");
    printf("jmp .Lrt_cf_ret\n");
    printf(".Lrt_cf_zero:\n");
    printf("mov rax, rdi\n");
    printf(".Lrt_cf_ret:\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("ret\n");
    printf(".Lrt_copy_nested:\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("push r14\n");
    printf("push r15\n");
    printf("sub rsp, 16\n");
    printf("mov rbx, rdi\n");
    printf("mov r15, rsi\n");
    // 葉フラグは詰め物スロットに退避する（再帰呼び出しでも渡す）
    printf("mov [rsp], rdx\n");
    printf("mov r12, [rdi-%d]\n", word);
    printf("lea r14, [r12*%d]\n", word);
    printf("lea rdi, [r14+%d]\n", header);
    printf("call malloc\n");
    asm_emit_array_alloc_check("r12");
    printf("mov r13, rax\n");
    // コピーはキャッシュを引き継がない（ヘッダ初期化で 0）
    emit_array_header_init("r13", "r12", "r12");
    printf("test r14, r14\n");
    printf("jz .Lrt_copy_done\n");
    printf("lea rdi, [r13+%d]\n", header);
    printf("mov rsi, rbx\n");
    printf("mov rdx, r14\n");
    printf("call memcpy\n");
    printf("xor r14, r14\n");
    printf(".Lrt_copy_loop:\n");
    printf("cmp r14, r12\n");
    printf("jae .Lrt_copy_done\n");
    printf("mov rdi, [r13+r14*%d+%d]\n", word, header);
    printf("mov rsi, r15\n");
    printf("sub rsi, 1\n");
    printf("mov rdx, [rsp]\n");
    printf("call __rt_spell_copy_array\n");
    printf("mov [r13+r14*%d+%d], rax\n", word, header);
    printf("inc r14\n");
    printf("jmp .Lrt_copy_loop\n");
    printf(".Lrt_copy_done:\n");
    printf("lea rax, [r13+%d]\n", header);
    printf("add rsp, 16\n");
    printf("pop r15\n");
    printf("pop r14\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("ret\n");
}

// 配列ブロックの決定的解放: rdi = 要素0の位置
// （0 なら何もしない）、rsi = 内側の配列をあと何段解放するか。
// __rt_spell_copy_array の鏡像で、要素の配列を再帰的に解放してから
// ブロック自身（要素0の16バイト手前）を free する
static void emit_rt_free_array(void) {
    printf("__rt_spell_free_array:\n");
    printf("test rdi, rdi\n");
    printf("jz .Lrt_free_ret\n");
    printf("test rsi, rsi\n");
    printf("jnz .Lrt_free_nested\n");
    if (layout_rangesum_cache_active()) {
        // 1次元配列の高速経路（rsi == 0）: 最小限の退避だけでキャッシュと本体を解放する
        printf("push rbx\n");
        printf("mov rbx, rdi\n");
        printf("cmp qword ptr [rbx-%d], 1\n", layout_array_header_bytes());
        printf("jbe .Lrt_free_flat_nocache\n");
        printf("mov rdi, [rbx-%d]\n", layout_array_header_bytes());
        printf("call free\n");
        printf(".Lrt_free_flat_nocache:\n");
        printf("lea rdi, [rbx-%d]\n", layout_array_header_bytes());
        printf("pop rbx\n");
        printf("jmp free\n");
    } else {
        // 1次元配列の高速経路（rsi == 0）: free への末尾ジャンプ
        printf("lea rdi, [rdi-%d]\n", layout_array_header_bytes());
        printf("jmp free\n");
    }
    printf(".Lrt_free_ret:\n");
    printf("ret\n");
    printf(".Lrt_free_nested:\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r14\n");
    printf("push r15\n");
    printf("sub rsp, 8\n");
    printf("mov rbx, rdi\n");
    printf("mov r15, rsi\n");
    printf("mov r12, [rdi-%d]\n", layout_word_bytes());
    printf("xor r14, r14\n");
    printf(".Lrt_free_loop:\n");
    printf("cmp r14, r12\n");
    printf("jae .Lrt_free_block\n");
    printf("mov rdi, [rbx+r14*%d]\n", layout_word_bytes());
    printf("lea rsi, [r15-1]\n");
    printf("call __rt_spell_free_array\n");
    printf("inc r14\n");
    printf("jmp .Lrt_free_loop\n");
    printf(".Lrt_free_block:\n");
    if (layout_rangesum_cache_active()) {
        // 配列と一緒に区間和キャッシュも解放する
        // （0 = 未構築、1 = 番兵は解放しない）
        printf("cmp qword ptr [rbx-%d], 1\n", layout_array_header_bytes());
        printf("jbe .Lrt_free_nocache\n");
        printf("mov rdi, [rbx-%d]\n", layout_array_header_bytes());
        printf("call free\n");
        printf(".Lrt_free_nocache:\n");
    }
    printf("lea rdi, [rbx-%d]\n", layout_array_header_bytes());
    // 手書きヘルパ内の呼び出しは自前で整列済み（emit_call 系は
    // 利用者関数の stack_depth を見るため使わない）
    printf("call free\n");
    printf("add rsp, 8\n");
    printf("pop r15\n");
    printf("pop r14\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("ret\n");
}

// rdi == 0 なら即座に戻る共通ガード（複製側は rax = rdi を返す）
static void emit_rt_null_guard(bool return_rdi) {
    printf("test rdi, rdi\n");
    int go = cg_new_label();
    printf("jne .L%d\n", go);
    if (return_rdi) {
        printf("mov rax, rdi\n");
    }
    printf("ret\n");
    printf(".L%d:\n", go);
}

// クラスごとのインスタンス解放ヘルパ: 配列フィールドは
// __rt_spell_free_array で深く解放する（要素がクラス型の配列は、
// free_array の深さ規約によりブロックだけが解放され、要素の
// インスタンスには触れない）。クラス型フィールドは深く解放しない
static void emit_enum_payloads(Class* klass, bool drop) {
    for (EnumVariant* variant = klass->variants; variant; variant = variant->next) {
        Type* payloads[MAX_PARAMS];
        bool has_owned = false;
        for (int i = 0; i < variant->npayload; i++) {
            Type* t = enum_payload_type(klass->type, variant, i);
            payloads[i] = t;
            has_owned |= t && (t->kind == TY_ARRAY || t->kind == TY_TUPLE || type_is_owned_class(t));
        }
        if (!has_owned) continue;
        int skip = cg_new_label();
        printf("cmp qword ptr [rbx], %d\n", variant->tag);
        printf("jne .L%d\n", skip);
        for (int i = 0; i < variant->npayload; i++) {
            Type* t = payloads[i];
            int offset = layout_tuple_component_offset(i + 1);
            if (!t || (t->kind != TY_ARRAY && t->kind != TY_TUPLE && !type_is_owned_class(t))) {
                continue;
            }
            printf("mov rdi, [rbx + %d]\n", offset);
            if (drop) {
                if (type_is_owned_class(t)) emit_free_vclass_call(t);
                else emit_free_value_call(t, copy_depth(t));
                continue;
            }
            if (t->kind == TY_ARRAY) {
                emit_copy_array_typed_call(t);
            } else if (t->kind == TY_TUPLE) {
                emit_copy_tuple_call(t, TUPLE_ALLOC_NESTED_COPY);
            } else {
                emit_copy_vclass_call(t);
            }
            printf("mov [r12 + %d], rax\n", offset);
        }
        printf(".L%d:\n", skip);
    }
}

// 呼び出し中の受け手なら解放しない（__rt_spell_pin_hold は rdi を保つ）
static void emit_pin_hold_guard(Class* klass) {
    if (!effect_record_pinned(klass->type)) {
        return;
    }
    int release = cg_new_label();
    printf("call __rt_spell_pin_hold\n");
    printf("test rax, rax\n");
    printf("je .L%d\n", release);
    printf("ret\n");
    printf(".L%d:\n", release);
    asm_rt_mark_pins();
}

// 呼び出し中の受け手の一覧。要素は（実体、解放を延ばしたか）の 2 ワード
static void emit_rt_pins(void) {
    printf(".data\n");
    printf(".balign 8\n");
    printf("__rt_spell_pins:\n.quad 0\n");
    printf("__rt_spell_pin_count:\n.quad 0\n");
    printf("__rt_spell_pin_cap:\n.quad 0\n");
    printf(".text\n");

    printf("__rt_spell_pin_push:\n");
    printf("mov rax, [rip + __rt_spell_pin_count]\n");
    printf("cmp rax, [rip + __rt_spell_pin_cap]\n");
    printf("jl .Lrt_pin_store\n");
    printf("push rdi\n");
    printf("mov rsi, [rip + __rt_spell_pin_cap]\n");
    printf("lea rsi, [rsi+rsi+16]\n");
    printf("mov [rip + __rt_spell_pin_cap], rsi\n");
    printf("shl rsi, 4\n");
    printf("mov rdi, [rip + __rt_spell_pins]\n");
    printf("call realloc\n");
    printf("test rax, rax\n");
    printf("jnz .Lrt_pin_grown\n");
    printf("call abort\n");
    printf(".Lrt_pin_grown:\n");
    printf("mov [rip + __rt_spell_pins], rax\n");
    printf("pop rdi\n");
    printf("mov rax, [rip + __rt_spell_pin_count]\n");
    printf(".Lrt_pin_store:\n");
    printf("shl rax, 4\n");
    printf("add rax, [rip + __rt_spell_pins]\n");
    printf("mov [rax], rdi\n");
    printf("mov qword ptr [rax+8], 0\n");
    printf("inc qword ptr [rip + __rt_spell_pin_count]\n");
    printf("ret\n");

    printf("__rt_spell_pin_hold:\n");
    printf("mov rax, [rip + __rt_spell_pin_count]\n");
    printf("mov rcx, [rip + __rt_spell_pins]\n");
    printf(".Lrt_pin_find:\n");
    printf("test rax, rax\n");
    printf("je .Lrt_pin_none\n");
    printf("dec rax\n");
    printf("mov rdx, rax\n");
    printf("shl rdx, 4\n");
    printf("cmp [rcx+rdx], rdi\n");
    printf("jne .Lrt_pin_find\n");
    printf("mov qword ptr [rcx+rdx+8], 1\n");
    printf("mov rax, 1\n");
    printf(".Lrt_pin_none:\n");
    printf("ret\n");

    printf("__rt_spell_pin_pop:\n");
    printf("dec qword ptr [rip + __rt_spell_pin_count]\n");
    printf("mov rcx, [rip + __rt_spell_pin_count]\n");
    printf("shl rcx, 4\n");
    printf("add rcx, [rip + __rt_spell_pins]\n");
    printf("xor eax, eax\n");
    printf("cmp qword ptr [rcx+8], 0\n");
    printf("cmovne rax, [rcx]\n");
    printf("ret\n");
}

static void emit_rt_free_inst(Class* klass, int vclass_id) {
    int saved_depth = cg_set_stack_depth(2); // 戻りアドレス + rbx -> 16B 整列済み
    if (vclass_id >= 0) {
        printf("__rt_spell_free_vclass_%d:\n", vclass_id);
    } else {
        printf("__rt_spell_free_");
        cg_print_klass_label(klass);
        printf(":\n");
    }
    if (klass->is_enum) {
        emit_rt_null_guard(false);
        emit_pin_hold_guard(klass);
        printf("push rbx\n");
        printf("mov rbx, rdi\n");
        emit_enum_payloads(klass, true);
        printf("mov rdi, rbx\n");
        cg_emit_rt_call("free");
        printf("pop rbx\n");
        printf("ret\n");
        cg_set_stack_depth(saved_depth);
        return;
    }
    bool has_free = false;
    for (Field* f = klass->fields; f; f = f->next) {
        if (f->type && (f->type->kind == TY_ARRAY
                || (f->type->kind == TY_TUPLE && !field_tuple_inline(f))
                || type_is_owned_class(f->type))) {
            has_free = true;
            break;
        }
    }
    if (!has_free && !klass->is_value) {
        printf("ret\n");
        cg_set_stack_depth(saved_depth);
        return;
    }
    emit_rt_null_guard(false);
    emit_pin_hold_guard(klass);
    printf("push rbx\n");
    printf("mov rbx, rdi\n");
    for (Field* f = klass->fields; f; f = f->next) {
        if (f->type && f->type->kind == TY_ARRAY) {
            printf("mov rdi, [rbx + %d]\n", f->offset);
            emit_free_value_call(f->type, copy_depth(f->type));
        }
        if (f->type && f->type->kind == TY_TUPLE
                && !field_tuple_inline(f)) {
            // タプル型フィールドはタプル用ヘルパで解放
            printf("mov rdi, [rbx + %d]\n", f->offset);
            emit_free_tuple_call(f->type);
        }
        if (f->type && type_is_owned_class(f->type)) {
            printf("mov rdi, [rbx + %d]\n", f->offset);
            emit_free_vclass_call(f->type);
        }
    }
    if (klass->is_value) {
        printf("mov rdi, rbx\n");
        cg_emit_rt_call("free");
    }
    printf("pop rbx\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

// タプル型ごとのコピー・解放ヘルパ本体。登録された
// 型についてだけ出す。コピーは要素スロットごとの複製（配列要素は
// 構造複製、タプル要素は再帰複製、それ以外は値のまま）で、解放は
// その鏡像。フレームは 16B 整列を保つ最小退避のみにする
static void emit_rt_copy_tuple(Type* t, int id) {
    int saved_depth = cg_set_stack_depth(4); // 戻りアドレス + rbx + r12 + 8B -> 16B 整列済み
    printf("__rt_spell_copy_tuple_%d:\n", id);
    emit_rt_null_guard(true);
    printf("push rbx\n");
    printf("push r12\n");
    printf("sub rsp, 8\n");
    printf("mov rbx, rdi\n");
    if (cg_tuple_alloc_count_enabled()) {
        printf("mov rcx, [rip + __spell_tuple_alloc_category]\n");
        printf("lea rdx, [rip + __spell_tuple_alloc_counts]\n");
        printf("inc qword ptr [rdx+rcx*%d]\n", layout_word_bytes());
    }
    printf("mov rdi, 1\n");
    printf("mov rsi, %d\n", layout_tuple_record_bytes(t));
    cg_emit_rt_call("calloc");
    printf("mov r12, rax\n");
    emit_copy_tuple_components(t, 0, true);
    printf("mov rax, r12\n");
    printf("add rsp, 8\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

// 子の格納領域は親が所有する。未格納の子領域は calloc の 0 の
// ままなので、配列の解放ヘルパへはそのまま渡せる。
static void emit_free_tuple_components(Type* type, int base) {
    for (int i = 0; i < type->count; i++) {
        Type* elem = type->elems[i];
        if (elem->kind == TY_ARRAY) {
            int slot = base + layout_tuple_component_offset(i);
            printf("mov rdi, [rbx + %d]\n", slot);
            emit_free_value_call(elem, copy_depth(elem));
        } else if (elem->kind == TY_TUPLE) {
            emit_free_tuple_components(elem, base + layout_tuple_payload_offset(type, i));
        } else if (type_is_owned_class(elem)) {
            int slot = base + layout_tuple_component_offset(i);
            printf("mov rdi, [rbx + %d]\n", slot);
            emit_free_vclass_call(elem);
        }
    }
}

static void emit_rt_free_tuple(Type* t, int id) {
    int saved_depth = cg_set_stack_depth(2); // 戻りアドレス + rbx -> 16B 整列済み
    printf("__rt_spell_free_tuple_%d:\n", id);
    emit_rt_null_guard(false);
    printf("push rbx\n");
    printf("mov rbx, rdi\n");
    emit_free_tuple_components(t, 0);
    printf("mov rdi, rbx\n");
    cg_emit_rt_call("free");
    printf("pop rbx\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

// 要素連鎖にタプルを含む配列型のコピー・解放ヘルパ本体。
static void emit_rt_copy_atuple(Type* t, int id) {
    int es = layout_array_elem_stride(t);
    int saved_depth = cg_set_stack_depth(6); // 戻りアドレス + 4 pushes + 8B -> 16B 整列済み
    printf("__rt_spell_copy_atuple_%d:\n", id);
    emit_rt_null_guard(true);
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("push r14\n");
    printf("sub rsp, 8\n");
    printf("mov rbx, rdi\n");
    printf("mov r12, [rdi-%d]\n", layout_word_bytes());
    if (es == layout_word_bytes()) {
        printf("lea rdi, [r12*%d+%d]\n", es, layout_array_header_bytes());
    } else {
        printf("mov rdi, r12\n");
        printf("imul rdi, %d\n", es);
        printf("add rdi, %d\n", layout_array_header_bytes());
    }
    cg_emit_rt_call("malloc");
    asm_emit_array_alloc_check("r12");
    printf("mov r13, rax\n");
    emit_array_header_init("r13", "r12", "r12");
    printf("xor r14, r14\n");
    int loop = cg_new_label();
    int done = cg_new_label();
    printf(".L%d:\n", loop);
    printf("cmp r14, r12\n");
    printf("jae .L%d\n", done);
    Type* et = t->elem;
    if (type_inline_eligible(et)) {
        printf("mov rax, r14\n");
        printf("imul rax, %d\n", es);
        printf("lea rsi, [rbx+rax]\n");
        printf("lea rdi, [r13+rax+%d]\n", layout_array_header_bytes());
        cg_emit_copy_tuple_words("rdi", "rsi", et->count, "rax");
    } else if (et->kind == TY_TUPLE) {
        printf("mov rdi, [rbx+r14*%d]\n", es);
        emit_copy_tuple_call(et, TUPLE_ALLOC_ARRAY_ELEM_COPY);
        printf("mov [r13+r14*%d+%d], rax\n", es, layout_array_header_bytes());
    } else if (et->kind == TY_ARRAY) {
        printf("mov rdi, [rbx+r14*%d]\n", es);
        emit_copy_array_typed_call(et);
        printf("mov [r13+r14*%d+%d], rax\n", es, layout_array_header_bytes());
    } else if (type_is_owned_class(et)) {
        printf("mov rdi, [rbx+r14*%d]\n", es);
        emit_copy_vclass_call(et);
        printf("mov [r13+r14*%d+%d], rax\n", es, layout_array_header_bytes());
    } else {
        printf("mov rax, [rbx+r14*%d]\n", es);
        printf("mov [r13+r14*%d+%d], rax\n", es, layout_array_header_bytes());
    }
    printf("inc r14\n");
    printf("jmp .L%d\n", loop);
    printf(".L%d:\n", done);
    printf("lea rax, [r13+%d]\n", layout_array_header_bytes());
    printf("add rsp, 8\n");
    printf("pop r14\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

static void emit_rt_free_atuple(Type* t, int id) {
    int es = layout_array_elem_stride(t);
    int saved_depth = cg_set_stack_depth(4); // 戻りアドレス + 3 pushes -> 16B 整列済み
    printf("__rt_spell_free_atuple_%d:\n", id);
    emit_rt_null_guard(false);
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("mov rbx, rdi\n");
    printf("mov r12, [rdi-%d]\n", layout_word_bytes());
    printf("xor r13, r13\n");
    int loop = cg_new_label();
    int done = cg_new_label();
    printf(".L%d:\n", loop);
    printf("cmp r13, r12\n");
    printf("jae .L%d\n", done);
    Type* et = t->elem;
    if ((et->kind == TY_TUPLE && !type_inline_eligible(et)) || et->kind == TY_ARRAY) {
        printf("mov rdi, [rbx+r13*%d]\n", es);
        emit_free_value_call(et, copy_depth(et));
    } else if (type_is_owned_class(et)) {
        printf("mov rdi, [rbx+r13*%d]\n", es);
        emit_free_vclass_call(et);
    }
    printf("inc r13\n");
    printf("jmp .L%d\n", loop);
    printf(".L%d:\n", done);
    if (layout_rangesum_cache_active()) {
        int nocache = cg_new_label();
        printf("cmp qword ptr [rbx-%d], 1\n", layout_array_header_bytes());
        printf("jbe .L%d\n", nocache);
        printf("mov rdi, [rbx-%d]\n", layout_array_header_bytes());
        cg_emit_rt_call("free");
        printf(".L%d:\n", nocache);
    }
    printf("lea rdi, [rbx-%d]\n", layout_array_header_bytes());
    cg_emit_rt_call("free");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

static void emit_rt_copy_vclass(Class* klass, int id) {
    int size = layout_class_instance_bytes(klass);
    int words = size / layout_word_bytes();
    int saved_depth = cg_set_stack_depth(4); // 戻りアドレス + rbx + r12 + 8B -> 16B 整列済み
    printf("__rt_spell_copy_vclass_%d:\n", id);
    emit_rt_null_guard(true);
    printf("push rbx\n");
    printf("push r12\n");
    printf("sub rsp, 8\n");
    printf("mov rbx, rdi\n");
    printf("mov rdi, %d\n", size);
    cg_emit_rt_call("malloc");
    printf("mov r12, rax\n");
    cg_emit_copy_tuple_words("r12", "rbx", words, "rdx");
    if (klass->is_enum) emit_enum_payloads(klass, false);
    for (Field* f = klass->fields; f; f = f->next) {
        if (!f->type) continue;
        if (f->type->kind == TY_ARRAY) {
            int skip = cg_new_label();
            printf("mov rdi, [rbx + %d]\n", f->offset);
            printf("test rdi, rdi\n");
            printf("je .L%d\n", skip);
            emit_copy_array_typed_call(f->type);
            printf("mov [r12 + %d], rax\n", f->offset);
            printf(".L%d:\n", skip);
        } else if (field_tuple_inline(f)) {
            int absent = cg_new_label();
            printf("cmp qword ptr [rbx + %d], 0\n", f->offset);
            printf("je .L%d\n", absent);
            printf("lea rax, [r12 + %d]\n", f->offset + layout_word_bytes());
            printf("mov [r12 + %d], rax\n", f->offset);
            printf(".L%d:\n", absent);
        } else if (f->type->kind == TY_TUPLE) {
            printf("mov rdi, [rbx + %d]\n", f->offset);
            emit_copy_tuple_call(f->type, TUPLE_ALLOC_NESTED_COPY);
            printf("mov [r12 + %d], rax\n", f->offset);
        } else if (type_is_owned_class(f->type)) {
            printf("mov rdi, [rbx + %d]\n", f->offset);
            emit_copy_vclass_call(f->type);
            printf("mov [r12 + %d], rax\n", f->offset);
        }
    }
    printf("mov rax, r12\n");
    printf("add rsp, 8\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("ret\n");
    cg_set_stack_depth(saved_depth);
}

static void emit_rt_tuple_helpers(bool is_copy) {
    bool progress = true;
    while (progress) {
        progress = false;
        for (TupleHelper* h = rt_tuple_helpers; h; h = h->next) {
            bool* emitted = is_copy ? &h->copy_emitted : &h->free_emitted;
            if (!*emitted) {
                *emitted = true;
                progress = true;
                if (is_copy) {
                    emit_rt_copy_tuple(h->type, h->id);
                } else {
                    emit_rt_free_tuple(h->type, h->id);
                }
            }
        }
        for (ArrayHelper* h = rt_array_helpers; h; h = h->next) {
            bool* emitted = is_copy ? &h->copy_emitted : &h->free_emitted;
            if (!*emitted) {
                *emitted = true;
                progress = true;
                if (is_copy) {
                    emit_rt_copy_atuple(h->type, h->id);
                } else {
                    emit_rt_free_atuple(h->type, h->id);
                }
            }
        }
        for (VClassHelper* h = rt_vclass_helpers; h; h = h->next) {
            bool* emitted = is_copy ? &h->copy_emitted : &h->free_emitted;
            if (!*emitted) {
                *emitted = true;
                progress = true;
                if (is_copy) {
                    emit_rt_copy_vclass(h->klass, h->id);
                } else {
                    emit_rt_free_inst(h->klass, h->id);
                }
            }
        }
    }
}

// インスタンス解放ヘルパが参照するタプル型の
// フィールドは、コピーヘルパの出力（copy_array の使用判定）
// より前に登録しておく
void asm_rt_prepare_free_inst_tuples(void) {
    for (FreeInstClass* f = rt_free_inst_classes; f; f = f->next) {
        for (Field* fld = f->klass->fields; fld; fld = fld->next) {
            if (fld->type && fld->type->kind == TY_TUPLE
                    && !field_tuple_inline(fld)) {
                tuple_helper_id(fld->type);
            }
        }
    }
}

// クラスインスタンス用チャンク式バンプアロケータ。
// rdi = 必要バイト数。16バイト整列・ゼロ初期化済みの領域を rax に返す。
static void emit_rt_arena_alloc(void) {
    int nz = cg_new_label();
    int slow = cg_new_label();
    printf("__rt_spell_arena_alloc:\n");
    printf("add rdi, 15\n");
    printf("and rdi, -16\n");
    printf("test rdi, rdi\n");
    printf("jnz .L%d\n", nz);
    printf("mov rdi, 16\n");
    printf(".L%d:\n", nz);
    printf("mov rax, [rip + __spell_arena_cur]\n");
    printf("lea rcx, [rax + rdi]\n");
    printf("cmp rcx, [rip + __spell_arena_end]\n");
    printf("ja .L%d\n", slow);
    printf("mov [rip + __spell_arena_cur], rcx\n");
    printf("ret\n");
    printf(".L%d:\n", slow);
    printf("push rbx\n");
    printf("push r12\n");
    printf("sub rsp, 8\n");
    printf("mov rbx, rdi\n");
    printf("mov r12, 65536\n");
    printf("cmp rbx, r12\n");
    printf("cmova r12, rbx\n");
    printf("mov rdi, 1\n");
    printf("mov rsi, r12\n");
    printf("call calloc\n");
    printf("lea rcx, [rax + r12]\n");
    printf("mov [rip + __spell_arena_end], rcx\n");
    printf("lea rcx, [rax + rbx]\n");
    printf("mov [rip + __spell_arena_cur], rcx\n");
    printf("add rsp, 8\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("ret\n");
    printf(".bss\n");
    printf("__spell_arena_cur:\n");
    printf(".zero %d\n", layout_word_bytes());
    printf("__spell_arena_end:\n");
    printf(".zero %d\n", layout_word_bytes());
    printf(".text\n");
}

void asm_emit_copy_free_runtime_helpers(void) {
    if (rt_used_arena_alloc) {
        emit_rt_arena_alloc();
    }
    // タプルのコピーヘルパ: copy_array を使うことが
    // あるため、その使用判定より前に出す
    emit_rt_tuple_helpers(true);
    if (rt_used_copy_array) {
        emit_rt_copy_array();
    }
    // インスタンス解放ヘルパは free_array を呼ぶことが
    // あるため、free_array 本体より先に出す（rt_used_free_array が
    // ここで立つことがある）
    for (FreeInstClass* f = rt_free_inst_classes; f; f = f->next) {
        emit_rt_free_inst(f->klass, -1);
    }
    // タプルの解放ヘルパ: free_array を使うことが
    // あるため、その使用判定より前に出す
    emit_rt_tuple_helpers(false);
    if (rt_used_pins) {
        emit_rt_pins();
    }
    if (rt_used_free_array) {
        emit_rt_free_array();
    }
}

// タプル確保カウンタの終了時レポート。カウンタ有効時
// だけ出す。stderr へ fd 2 の dprintf で分類ごとに1行出す
void asm_emit_tuple_alloc_report(void) {
    static const char* names[TUPLE_ALLOC_CATEGORY_COUNT] = {
        "literal",
        "independent_copy",
        "param_copy",
        "fill_copy",
        "capture_copy",
        "nested_copy",
        "array_elem_copy",
        "other_copy",
        "return_box",
        "boxed_store",
        "boundary_box",
    };
    printf("__spell_tuple_alloc_report:\n");
    printf("sub rsp, 8\n");
    for (int i = 0; i < TUPLE_ALLOC_CATEGORY_COUNT; i++) {
        printf("mov rdi, 2\n");
        printf("lea rsi, [rip + __spell_tuple_alloc_fmt_%d]\n", i);
        printf("mov rdx, [rip + __spell_tuple_alloc_counts + %d]\n",
            i * layout_word_bytes());
        printf("xor eax, eax\n");
        printf("call dprintf\n");
    }
    printf("add rsp, 8\n");
    printf("ret\n");
    for (int i = 0; i < TUPLE_ALLOC_CATEGORY_COUNT; i++) {
        char fmt[128];
        int len = snprintf(fmt, sizeof(fmt), "spell tuple allocs: %s=%%ld\n", names[i]);
        printf("__spell_tuple_alloc_fmt_%d:\n", i);
        asm_emit_byte_list(fmt, len + 1);
    }
}
