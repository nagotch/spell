#include "spell.h"
#include "typecheck_internal.h"

// 型そのものの道具: 型の比較・表示・変換と、グローバル変数の型表。

Type ty_int = { TY_INT, NULL };
Type ty_i32 = { TY_I32, NULL };
Type ty_u8 = { TY_U8, NULL };
Type ty_inf = { TY_INF, NULL };
Type ty_float = { TY_FLOAT, NULL };
Type ty_char = { TY_CHAR, NULL };
Type ty_array = { TY_ARRAY, NULL };
Type ty_unknown = { TY_UNKNOWN, NULL };
Type ty_void = { TY_VOID, NULL };

// spell_rangesum_used is stored in CompileContext.rangesum_used

// ---- 格納レイアウト問い合わせ層 ----
//
// ここが「型と格納場所から格納形を引く」唯一の入口。
// 小型スカラタプルはローカル・配列要素・関数境界（引数・戻り値）・
// グローバル・クラスフィールド・ラムダ捕捉環境でインライン化する。
// 単独格納サイズと配列要素ストライドは
// 別の問い合わせであり、char は単独値・フィールドでは1ワード、配列要素では
// 1バイト。インラインタプルはローカル拡張領域・配列要素・関数境界・
// 捕捉環境で成分ワード数ぶんを占める。グローバルとフィールドには
// 成分と、最初の代入まで NULL の参照ワードを置く。

static bool type_is_bool_scalar(const Type* type) {
    if (!type || type->kind != TY_CLASS || !type->klass) {
        return false;
    }
    return class_has_lang(type->klass, "bool");
}

bool type_is_inline_scalar(const Type* type) {
    return type && (type->kind == TY_INT || type->kind == TY_INF
        || type->kind == TY_FLOAT || type_is_bool_scalar(type));
}

bool type_is_value_class(Type* type) {
    if (!type || type->kind != TY_CLASS || !type->klass) {
        return false;
    }
    Class* origin = type->klass->origin ? type->klass->origin : type->klass;
    return origin->is_value;
}

bool type_is_scalar_value_class(Type* type) {
    if (!type_is_value_class(type)) return false;
    for (Field* field = layout_class(type)->fields; field; field = field->next) {
        if (!type_is_inline_scalar(field->type)) return false;
    }
    return true;
}

// 束縛で複製し、所有者がいなくなったら解放する型か。str は中身を
// 写す代わりに共有数を増減する
bool type_is_owned_class(Type* type) {
    return type_is_value_class(type) || type_is_enum_class(type) || is_str_type(type);
}

bool type_is_enum_class(Type* type) {
    if (!type || type->kind != TY_CLASS || !type->klass) {
        return false;
    }
    Class* origin = type->klass->origin ? type->klass->origin : type->klass;
    return origin->is_enum;
}

EnumVariant* find_enum_variant(Class* klass, const char* name, int len) {
    if (!klass) return NULL;
    Class* origin = klass->origin ? klass->origin : klass;
    if (!origin->is_enum) return NULL;
    for (EnumVariant* v = origin->variants; v; v = v->next) {
        if (v->len == len && !memcmp(v->name, name, (size_t)len)) {
            return v;
        }
    }
    return NULL;
}

EnumVariant* find_any_enum_variant(const char* name, int len, Class** out_klass) {
    for (Class* k = spell_all_classes(); k; k = k->next) {
        if (!k->is_enum || k->origin) continue;
        for (EnumVariant* v = k->variants; v; v = v->next) {
            if (v->len == len && !memcmp(v->name, name, (size_t)len)) {
                if (out_klass) *out_klass = k;
                return v;
            }
        }
    }
    return NULL;
}

bool type_inline_eligible(Type* type) {
    if (!type || type->kind != TY_TUPLE || type->count < 2
            || type->count > SPELL_LAYOUT_INLINE_MAX_WORDS) {
        return false;
    }
    for (int i = 0; i < type->count; i++) {
        if (!type_is_inline_scalar(type->elems[i])) {
            return false;
        }
    }
    return true;
}

TypeLayout type_layout_at(Type* type, LayoutPlace place) {
    TypeLayout layout;
    memset(&layout, 0, sizeof(layout));
    layout.logical_words = 1;
    layout.storage_bytes = 8;
    layout.array_elem_stride_bytes = 8;
    layout.alignment_bytes = 8;
    layout.copy_kind = LAYOUT_COPY_BITWISE;
    if (!type) {
        return layout;
    }
    switch (type->kind) {
        case TY_VOID:
            layout.logical_words = 0;
            layout.storage_bytes = 0;
            layout.array_elem_stride_bytes = 0;
            layout.alignment_bytes = 1;
            break;
        case TY_I32:
            layout.array_elem_stride_bytes = 4;
            if (place == LAYOUT_PLACE_ARRAY_ELEM) {
                layout.storage_bytes = 4;
                layout.alignment_bytes = 4;
            }
            break;
        case TY_U8:
            layout.array_elem_stride_bytes = 1;
            if (place == LAYOUT_PLACE_ARRAY_ELEM) {
                layout.storage_bytes = 1;
                layout.alignment_bytes = 1;
            }
            break;
        case TY_CHAR:
            // 1バイト化は [char] の要素ストライドだけ。
            // 単独値・フィールド等の格納は従来どおり1ワードであり、
            // フィールド配置に要素ストライドを流用してはいけない
            layout.array_elem_stride_bytes = 1;
            if (place == LAYOUT_PLACE_ARRAY_ELEM) {
                layout.storage_bytes = 1;
                layout.alignment_bytes = 1;
            }
            break;
        case TY_ARRAY:
            layout.copy_kind = LAYOUT_COPY_ARRAY;
            layout.owns_value_storage = true;
            break;
        case TY_TUPLE:
            layout.logical_words = type->count;
            layout.copy_kind = LAYOUT_COPY_TUPLE_RECORD;
            layout.owns_value_storage = true;
            layout.inline_eligible = type_inline_eligible(type);
            if (layout.inline_eligible
                    && (place == LAYOUT_PLACE_LOCAL
                        || place == LAYOUT_PLACE_ARRAY_ELEM
                        || place == LAYOUT_PLACE_BOUNDARY
                        || place == LAYOUT_PLACE_GLOBAL
                        || place == LAYOUT_PLACE_FIELD
                        || place == LAYOUT_PLACE_CAPTURE)) {
                layout.inline_active = true;
                layout.storage_bytes = type->count * layout_word_bytes();
                layout.array_elem_stride_bytes = layout.storage_bytes;
                if (place == LAYOUT_PLACE_GLOBAL || place == LAYOUT_PLACE_FIELD) {
                    // 先頭は未格納時の NULL を表現できる参照ワード。
                    layout.storage_bytes += layout_word_bytes();
                }
                // 成分はスカラだけなので、複製はワード複写で済み、
                // インライン格納そのものは所有するヒープを持たない
                layout.copy_kind = LAYOUT_COPY_BITWISE;
                layout.owns_value_storage = false;
            }
            break;
        case TY_CLASS:
            layout.copy_kind = LAYOUT_COPY_REFERENCE;
            if (type_is_bool_scalar(type)) {
                layout.array_elem_stride_bytes = 1;
                if (place == LAYOUT_PLACE_ARRAY_ELEM) {
                    layout.storage_bytes = 1;
                    layout.alignment_bytes = 1;
                }
            }
            break;
        default:
            break;
    }
    return layout;
}

int layout_array_elem_stride_bytes(Type* elem_type) {
    return type_layout_at(elem_type, LAYOUT_PLACE_ARRAY_ELEM).array_elem_stride_bytes;
}

ValueTransferKind layout_bind_transfer_kind(Type* type, bool fresh, bool borrowed) {
    if (borrowed) {
        return TRANSFER_BORROW;
    }
    // 束縛先はローカル等の単独格納。コピー種別は現行では場所によらない
    LayoutCopyKind copy_kind = type_layout_at(type, LAYOUT_PLACE_LOCAL).copy_kind;
    // インラインタプルも値セマンティクスでは独立コピーが必要。
    // 複製の実体がワード複写でも、束縛地点では ND_TCOPY の意味を保つ
    if (copy_kind == LAYOUT_COPY_ARRAY || copy_kind == LAYOUT_COPY_TUPLE_RECORD
            || type_inline_eligible(type) || type_is_owned_class(type)) {
        // フレッシュ値は既に受け手だけのものなので、複製でなく所有移転。
        // そうでなければ値セマンティクスのため独立コピーが要る
        return fresh ? TRANSFER_OWNERSHIP : TRANSFER_INDEPENDENT_COPY;
    }
    return TRANSFER_BITWISE;
}

int layout_word_bytes(void) {
    return 8;
}

int layout_stack_words(int bytes) {
    return bytes / layout_word_bytes();
}

int layout_align_frame_bytes(int bytes) {
    return (bytes + 15) / 16 * 16;
}

int layout_frame_slot_index(int offset) {
    return offset / layout_word_bytes();
}

int layout_frame_slot_offset(int index) {
    return index * layout_word_bytes();
}

int layout_next_frame_offset(int offset) {
    return offset + layout_word_bytes();
}

int layout_frame_offset_after(int offset, int slots) {
    return offset + slots * layout_word_bytes();
}

int layout_param_offset(int index) {
    // 引数スロットはフレーム先頭から1始まり（第0引数が offset 8）
    return layout_frame_slot_offset(index + 1);
}

int layout_param_index(int offset) {
    return layout_frame_slot_index(offset) - 1;
}

int layout_param_area_bytes(int nparams) {
    return nparams * layout_word_bytes();
}

int layout_capture_offset(int index) {
    return index * layout_word_bytes();
}

int layout_capture_bytes(Type* type) {
    TypeLayout layout = type_layout_at(type, LAYOUT_PLACE_CAPTURE);
    return layout.inline_active ? layout.storage_bytes : layout_word_bytes();
}

int layout_closure_capture_offset(int env_offset) {
    return 2 * layout_word_bytes() + env_offset;
}

bool layout_rangesum_cache_active(void) {
    return spell_rangesum_used;
}

int layout_array_header_bytes(void) {
    // 通常は [cap][len] の2ワード。要素0の位置が配列値のポインタに
    // なる。区間和キャッシュが有効なプログラムでは
    // 先頭にキャッシュポインタの1ワードが付いて [cache][cap][len]
    // になり、cap / len の要素0からの距離は変わらない
    return (layout_rangesum_cache_active() ? 3 : 2) * layout_word_bytes();
}

int layout_array_cap_offset(void) {
    return layout_array_header_bytes() - 2 * layout_word_bytes();
}

int layout_array_len_offset(void) {
    return layout_array_header_bytes() - layout_word_bytes();
}

int layout_array_block_bytes(int length, int elem_stride) {
    return layout_array_header_bytes() + length * elem_stride;
}

int layout_array_elem_stride(Type* array_type) {
    if (!array_type || array_type->kind != TY_ARRAY || !array_type->elem) {
        return layout_word_bytes();
    }
    return layout_array_elem_stride_bytes(array_type->elem);
}

int layout_array_elem_offset(int index, int elem_stride) {
    return index * elem_stride;
}

int layout_tuple_record_bytes(Type* tuple_type) {
    if (!tuple_type || tuple_type->kind != TY_TUPLE) {
        return layout_word_bytes();
    }
    return layout_tuple_payload_offset(tuple_type, tuple_type->count);
}

int layout_tuple_component_offset(int index) {
    return index * layout_word_bytes();
}

// 成分スロットの後ろに子レコードを並べる。タプル成分のスロット
// には親レコード内のアドレス（未格納なら従来どおり 0）が入る。
int layout_tuple_payload_offset(Type* tuple_type, int index) {
    int offset = layout_tuple_component_offset(tuple_type->count);
    for (int i = 0; i < index; i++) {
        Type* elem = tuple_type->elems[i];
        if (elem->kind == TY_TUPLE) {
            offset += layout_tuple_record_bytes(elem);
        }
    }
    return offset;
}

int layout_field_bytes(Type* field_type) {
    // フィールドは単独格納であり、配列要素ストライドとは別物
    // （char フィールドが将来許されても1ワードを占める）
    return type_layout_at(field_type, LAYOUT_PLACE_FIELD).storage_bytes;
}

int layout_class_instance_bytes(Class* klass) {
    int size = 0;
    if (klass && klass->is_enum) {
        for (EnumVariant* variant = klass->variants; variant; variant = variant->next) {
            int bytes = (1 + variant->npayload) * layout_word_bytes();
            if (bytes > size) size = bytes;
        }
    }
    if (klass) {
        for (Field* field = klass->fields; field; field = field->next) {
            size += layout_field_bytes(field->type);
        }
    }
    if (klass && klass->type && is_str_type(klass->type)) {
        size += layout_word_bytes();
    }
    // フィールドの無い実体も、従来どおり1ワード確保する
    return size > 0 ? size : layout_word_bytes();
}

// 型の比較。strict でない間は「不明な型は全部と一致する」緩い比較、
// strict では不明な型同士だけを一致とする厳密な比較（実体化のキャッシュ用）
static bool type_cmp(Type* a, Type* b, bool strict) {
    if (!strict) {
        // 緩い比較では型変数同士は名前が違っても一致とする（元の type_equals の挙動）
        if (a->kind == TY_VAR && b->kind == TY_VAR) {
            return true;
        }
        if (a->kind == TY_UNKNOWN || b->kind == TY_UNKNOWN) {
            return true;
        }
        // アドレスの実体は int なので、緩い比較では int と互換とする。
        //`int` の変数へアドレスを代入する・その逆を許し、
        // 判定は変数に記録された型の側で行う
        if ((a->kind == TY_ADDR && b->kind == TY_INT)
                || (a->kind == TY_INT && b->kind == TY_ADDR)) {
            return true;
        }
    }
    if (a->kind != b->kind) {
        return false;
    }
    if (a->kind == TY_ARRAY) {
        return type_cmp(a->elem, b->elem, strict);
    }
    if (a->kind == TY_TUPLE) {
        if (a->count != b->count) {
            return false;
        }
        for (int i = 0; i < a->count; i++) {
            if (!type_cmp(a->elems[i], b->elems[i], strict)) {
                return false;
            }
        }
        return true;
    }
    if (a->kind == TY_ADDR) {
        Type* ea = a->elem ? a->elem : &ty_unknown;
        Type* eb = b->elem ? b->elem : &ty_unknown;
        return type_cmp(ea, eb, strict);
    }
    if (a->kind == TY_CLASS) {
        Class* ka = a->klass->origin ? a->klass->origin : a->klass;
        Class* kb = b->klass->origin ? b->klass->origin : b->klass;
        if (ka != kb) {
            return false;
        }
        if (a->targ_count != b->targ_count) {
            return false;
        }
        for (int i = 0; i < a->targ_count; i++) {
            if (!type_cmp(a->targs[i], b->targs[i], strict)) {
                return false;
            }
        }
        return true;
    }
    if (a->kind == TY_NUM) {
        return a->val == b->val;
    }
    if (a->kind == TY_VAR) {
        return a->len == b->len && !memcmp(a->name, b->name, a->len);
    }
    if (a->kind == TY_FUNC) {
        if (a->func_nparams != b->func_nparams) {
            return false;
        }
        for (int i = 0; i < a->func_nparams; i++) {
            Type* pa = a->func_params[i] ? a->func_params[i] : &ty_unknown;
            Type* pb = b->func_params[i] ? b->func_params[i] : &ty_unknown;
            if (!type_cmp(pa, pb, strict)) {
                return false;
            }
        }
        Type* ra = a->func_ret ? a->func_ret : &ty_unknown;
        Type* rb = b->func_ret ? b->func_ret : &ty_unknown;
        return type_cmp(ra, rb, strict);
    }
    return true;
}

bool type_equals(Type* a, Type* b) {
    return type_cmp(a, b, false);
}

bool type_strict_equals(Type* a, Type* b) {
    return type_cmp(a, b, true);
}

static char* type_text_append(char* p, char* end, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int written = vsnprintf(p, (size_t)(end - p) + 1, fmt, ap);
    va_end(ap);
    return written < 0 || written > end - p ? end : p + written;
}

static char* type_text_write(Type* type, char* p, char* end) {
    if (p == end) return p;
    switch (type->kind) {
        case TY_INT:
            p = type_text_append(p, end, "int");
            break;
        case TY_INF:
            p = type_text_append(p, end, "inf");
            break;
        case TY_FLOAT:
            p = type_text_append(p, end, "float");
            break;
        case TY_I32:
            p = type_text_append(p, end, "i32");
            break;
        case TY_U8:
            p = type_text_append(p, end, "u8");
            break;
        case TY_CHAR:
            p = type_text_append(p, end, "char");
            break;
        case TY_ARRAY:
            p = type_text_append(p, end, "[");
            p = type_text_write(type->elem, p, end);
            p = type_text_append(p, end, "]");
            break;
        case TY_TUPLE:
            p = type_text_append(p, end, "(");
            for (int i = 0; i < type->count; i++) {
                if (i > 0) {
                    p = type_text_append(p, end, ", ");
                }
                p = type_text_write(type->elems[i], p, end);
            }
            if (type->count == 1) {
                p = type_text_append(p, end, ",");
            }
            p = type_text_append(p, end, ")");
            break;
        case TY_UNKNOWN:
            p = type_text_append(p, end, "unknown");
            break;
        case TY_VOID:
            p = type_text_append(p, end, "void");
            break;
        case TY_NUM:
            p = type_text_append(p, end, "%ld", type->val);
            break;
        case TY_CLASS: {
            char* alias;
            int alias_len;
            if (prelude_alias_name(type, &alias, &alias_len)) {
                p = type_text_append(p, end, "%.*s", alias_len, alias);
                break;
            }
            p = type_text_append(p, end, "%.*s", type->klass->len, type->klass->name);
            if (type->targ_count > 0) {
                p = type_text_append(p, end, "<");
                for (int i = 0; i < type->targ_count; i++) {
                    if (i > 0) {
                        p = type_text_append(p, end, ", ");
                    }
                    p = type_text_write(type->targs[i], p, end);
                }
                p = type_text_append(p, end, ">");
            }
            break;
        }
        case TY_VAR:
            p = type_text_append(p, end, "%.*s", type->len, type->name);
            break;
        case TY_ADDR:
            p = type_text_append(p, end, "&");
            p = type_text_write(type->elem ? type->elem : &ty_unknown, p, end);
            break;
        case TY_FUNC:
            p = type_text_append(p, end, "fn(");
            for (int i = 0; i < type->func_nparams; i++) {
                if (i > 0) {
                    p = type_text_append(p, end, ", ");
                }
                p = type_text_write(type->func_params[i] ? type->func_params[i] : &ty_unknown, p, end);
            }
            p = type_text_append(p, end, ") -> ");
            p = type_text_write(type->func_ret ? type->func_ret : &ty_unknown, p, end);
            break;
    }
    return p;
}

char* type_text(Type* type) {
    // 1つのエラーメッセージの中で複数回呼ばれても上書きし合わないよう、
    // バッファを4つ使い回す（呼び出し側で strcpy し直す手間をなくすため）
    static char bufs[4][256];
    static int next = 0;
    char* buf = bufs[next];
    next = (next + 1) % 4;
    type_text_write(type, buf, buf + sizeof(bufs[0]) - 1);
    return buf;
}

typedef struct GVarType GVarType;
struct GVarType {
    char* name;
    int len;
    Type* type;
    GVarType* next;
};
static GVarType* global_types;

Type* find_global_type(Node* node) {
    for (GVarType* g = global_types; g; g = g->next) {
        if (g->len == node->len && !memcmp(g->name, node->name, g->len)) {
            return g->type;
        }
    }
    return &ty_unknown;
}

void record_global_type(Node* node, Type* type) {
    for (GVarType* g = global_types; g; g = g->next) {
        if (g->len == node->len && !memcmp(g->name, node->name, g->len)) {
            g->type = type;
            return;
        }
    }
    GVarType* g = calloc(1, sizeof(GVarType));
    g->name = node->name;
    g->len = node->len;
    g->type = type;
    g->next = global_types;
    global_types = g;
}

Type* array_type(Type* elem) {
    Type* t = calloc(1, sizeof(Type));
    t->kind = TY_ARRAY;
    t->elem = elem;
    return t;
}

// 数値の型引数
Type* num_type(long val) {
    Type* t = calloc(1, sizeof(Type));
    t->kind = TY_NUM;
    t->val = val;
    return t;
}

// タプル型。要素型の並びは複製して持つ（呼び出し側の
// 配列は使い捨てでよい）。同一性は構造比較（type_cmp）で決まる
Type* tuple_type(Type* elems[], int count) {
    Type* t = calloc(1, sizeof(Type));
    t->kind = TY_TUPLE;
    t->count = count;
    t->elems = calloc(count > 0 ? count : 1, sizeof(Type*));
    for (int i = 0; i < count; i++) {
        t->elems[i] = elems[i];
    }
    return t;
}

// `&` の結果の型。elem は指す先の型、不明なら NULL
Type* addr_type(Type* elem) {
    Type* t = calloc(1, sizeof(Type));
    t->kind = TY_ADDR;
    t->elem = elem;
    return t;
}

Type* func_type(Type* params[], int nparams, Type* ret) {
    Type* t = calloc(1, sizeof(Type));
    t->kind = TY_FUNC;
    t->func_nparams = nparams;
    for (int i = 0; i < nparams && i < MAX_PARAMS; i++) {
        t->func_params[i] = params[i];
    }
    t->func_ret = ret;
    return t;
}

// tmpl の型パラメータ名と targs を位置で対応させて置換する（再帰本体）
static Type* subst_type_rec(Type* t, Class* tmpl, Type* targs[]) {
    if (!t) {
        return NULL;
    }
    switch (t->kind) {
        case TY_VAR:
            for (int i = 0; i < tmpl->tparam_count; i++) {
                if (t->len == tmpl->tparam_lens[i] && !memcmp(t->name, tmpl->tparams[i], t->len)) {
                    return targs[i];
                }
            }
            return t;
        case TY_ARRAY:
            return array_type(subst_type_rec(t->elem, tmpl, targs));
        case TY_TUPLE: {
            Type* elems[SPELL_TUPLE_MAX];
            for (int i = 0; i < t->count && i < SPELL_TUPLE_MAX; i++) {
                elems[i] = subst_type_rec(t->elems[i], tmpl, targs);
            }
            return tuple_type(elems, t->count);
        }
        case TY_ADDR:
            return addr_type(subst_type_rec(t->elem, tmpl, targs));
        case TY_CLASS:
            if (t->targ_count > 0) {
                Type* nt = calloc(1, sizeof(Type));
                nt->kind = TY_CLASS;
                nt->klass = t->klass;
                nt->targ_count = t->targ_count;
                for (int i = 0; i < t->targ_count; i++) {
                    nt->targs[i] = subst_type_rec(t->targs[i], tmpl, targs);
                    // `Pos<M>` の M が決まったら、Pos の範囲と照合する
                    if (t->klass->tparam_is_num[i] && nt->targs[i]->kind == TY_NUM) {
                        check_num_targ(t->klass, i, nt->targs[i]->val, NULL);
                    }
                }
                return nt;
            }
            return t;
        case TY_FUNC: {
            Type* nt = calloc(1, sizeof(Type));
            nt->kind = TY_FUNC;
            nt->func_nparams = t->func_nparams;
            for (int i = 0; i < t->func_nparams; i++) {
                Type* p = subst_type_rec(t->func_params[i], tmpl, targs);
                nt->func_params[i] = (p && (p->kind == TY_CHAR || p->kind == TY_I32 || p->kind == TY_U8)) ? &ty_int : p;
            }
            Type* r = subst_type_rec(t->func_ret, tmpl, targs);
            nt->func_ret = (r && (r->kind == TY_CHAR || r->kind == TY_I32 || r->kind == TY_U8)) ? &ty_int : r;
            nt->func_param_defaulted = t->func_param_defaulted;
            return nt;
        }
        default:
            return t;
    }
}

// 型パラメータの置換。最上位の結果が素の char になった場合は int に
// 正規化する: 型パラメータ T が [char] の要素として
// 使われる位置では要素の格納形式のまま残るが、T 自体が値の位置
// （引数・戻り値・フィールド）に現れる場合は、要素を読むときと
// 同じく int の値として扱う。配列の中の置換は再帰本体が担い、
// [char] の形は崩さない
Type* subst_type(Type* t, Class* tmpl, Type* targs[]) {
    if (!tmpl) {
        return t;
    }
    Type* r = subst_type_rec(t, tmpl, targs);
    if (r && (r->kind == TY_CHAR || r->kind == TY_I32 || r->kind == TY_U8)) {
        return &ty_int;
    }
    return r;
}

Type* enum_payload_type(Type* type, EnumVariant* variant, int index) {
    Class* klass = type->klass;
    Class* tmpl = klass->origin ? klass->origin : klass;
    return subst_type(variant->payload_types[index], tmpl, type->targs);
}

bool type_has_unknown(Type* t) {
    if (!t) {
        return false;
    }
    switch (t->kind) {
        case TY_UNKNOWN:
            return true;
        case TY_ARRAY:
            return type_has_unknown(t->elem);
        case TY_TUPLE:
            for (int i = 0; i < t->count; i++) {
                if (type_has_unknown(t->elems[i])) {
                    return true;
                }
            }
            return false;
        case TY_ADDR:
            return !t->elem || type_has_unknown(t->elem);
        case TY_CLASS:
            for (int i = 0; i < t->targ_count; i++) {
                if (type_has_unknown(t->targs[i])) {
                    return true;
                }
            }
            return false;
        case TY_FUNC:
            for (int i = 0; i < t->func_nparams; i++) {
                if (type_has_unknown(t->func_params[i])) {
                    return true;
                }
            }
            return type_has_unknown(t->func_ret);
        default:
            return false;
    }
}

// 不明な型（TY_UNKNOWN）を、型の構造を保ったまま int で置き換えた
// 型を返す。空リテラル由来の [unknown] や [[unknown]] を実体化でき
// る形にするための既定化で、不明な部分だけが int になる（[[unknown]]
// は [[int]]。要素型ごと int に潰してはいけない）。不明を含まない
// 型はそのまま返す
Type* type_default_unknown(Type* t) {
    if (!t || !type_has_unknown(t)) {
        return t;
    }
    switch (t->kind) {
        case TY_UNKNOWN:
            return &ty_int;
        case TY_ARRAY:
            return array_type(type_default_unknown(t->elem));
        case TY_TUPLE: {
            Type* elems[SPELL_TUPLE_MAX];
            for (int i = 0; i < t->count && i < SPELL_TUPLE_MAX; i++) {
                elems[i] = type_default_unknown(t->elems[i]);
            }
            return tuple_type(elems, t->count);
        }
        case TY_ADDR:
            return addr_type(t->elem ? type_default_unknown(t->elem) : NULL);
        case TY_CLASS: {
            Type* nt = calloc(1, sizeof(Type));
            *nt = *t;
            for (int i = 0; i < t->targ_count; i++) {
                nt->targs[i] = type_default_unknown(t->targs[i]);
            }
            return nt;
        }
        case TY_FUNC: {
            Type* params[MAX_PARAMS];
            for (int i = 0; i < t->func_nparams && i < MAX_PARAMS; i++) {
                params[i] = type_default_unknown(t->func_params[i]);
            }
            Type* nt = func_type(params, t->func_nparams, type_default_unknown(t->func_ret));
            nt->func_param_defaulted = t->func_param_defaulted;
            return nt;
        }
        default:
            return t;
    }
}

Type* adopt_type(Type* anno, Type* rhs) {
    if (rhs->kind == TY_UNKNOWN) {
        return anno;
    }
    if (anno->kind == TY_ARRAY && rhs->kind == TY_ARRAY) {
        Type* elem = adopt_type(anno->elem, rhs->elem);
        if (elem == rhs->elem) {
            return rhs;
        }
        return array_type(elem);
    }
    if (anno->kind == TY_TUPLE && rhs->kind == TY_TUPLE
            && anno->count == rhs->count) {
        // タプルは要素ごとに注釈側を取り込む（配列と同じ
        // 流儀で、要素型が全て右辺と同じなら右辺の型をそのまま返す）
        Type* elems[SPELL_TUPLE_MAX];
        bool same = true;
        for (int i = 0; i < anno->count && i < SPELL_TUPLE_MAX; i++) {
            elems[i] = adopt_type(anno->elems[i], rhs->elems[i]);
            if (elems[i] != rhs->elems[i]) {
                same = false;
            }
        }
        if (same) {
            return rhs;
        }
        return tuple_type(elems, anno->count);
    }
    return rhs;
}

// アドレスが外へ渡る格納先は付け替え前の箱を参照できるようにする。
LVar* find_global_slot(const Node* node) {
    if (!node->name) {
        return NULL;
    }
    for (LVar* var = globals; var; var = var->next) {
        if (var->len == node->len && !memcmp(var->name, node->name, var->len)) {
            return var;
        }
    }
    return NULL;
}

bool global_tuple_inline(Node* node) {
    if (!type_layout_at(find_global_type(node), LAYOUT_PLACE_GLOBAL).inline_active) {
        return false;
    }
    LVar* var = find_global_slot(node);
    return var && !var->keep_tuple_box;
}

Field* member_field(const Node* node) {
    if (node->kind != ND_MEMBER || node->func || !node->klass) {
        return NULL;
    }
    for (Field* f = node->klass->fields; f; f = f->next) {
        if (f->offset == node->offset && f->len == node->len
                && !memcmp(f->name, node->name, f->len)) {
            return f;
        }
    }
    return NULL;
}

bool field_tuple_inline(const Field* field) {
    return field && !field->keep_tuple_box
        && type_layout_at(field->type, LAYOUT_PLACE_FIELD).inline_active;
}

bool capture_tuple_inline(const Capture* capture) {
    return capture && !capture->keep_tuple_box && !capture->by_ref
        && type_layout_at(capture->type, LAYOUT_PLACE_CAPTURE).inline_active;
}

// __rt_spell_copy_array / __rt_spell_free_array の深さ引数: 配列の入れ子段数 - 1
int copy_depth(Type* t) {
    int depth = 0;
    for (; t && t->kind == TY_ARRAY; t = t->elem) {
        depth++;
    }
    return depth > 0 ? depth - 1 : 0;
}

#define FN_BUCKETS 4096
static Function* fn_heads[FN_BUCKETS];
static Function* fn_tails[FN_BUCKETS];
static Function* fn_indexed;

static unsigned fn_hash(const char* name, int len) {
    unsigned h = 2166136261u;
    for (int i = 0; i < len; i++) {
        h = (h ^ (unsigned char)name[i]) * 16777619u;
    }
    return h % FN_BUCKETS;
}

void fn_index_add(Function* fn) {
    unsigned h = fn_hash(fn->name, fn->len);
    fn->name_next = NULL;
    if (fn_heads[h]) {
        fn_tails[h]->name_next = fn;
    } else {
        fn_heads[h] = fn;
    }
    fn_tails[h] = fn;
}

void fn_index_build(Function* prog) {
    memset(fn_heads, 0, sizeof(fn_heads));
    fn_indexed = prog;
    for (Function* fn = prog; fn; fn = fn->next) {
        fn_index_add(fn);
    }
}

Function* fn_index_bucket(const char* name, int len) {
    return fn_heads[fn_hash(name, len)];
}

// プログラム関数リストからクラスに属さない素の関数を名前で引く
Function* find_plain_function(Function* prog, const char* name, int len) {
    bool indexed = prog == fn_indexed;
    for (Function* fn = indexed ? fn_index_bucket(name, len) : prog; fn;
            fn = indexed ? fn->name_next : fn->next) {
        if (!fn->klass && fn->len == len && !memcmp(fn->name, name, len)) {
            return fn;
        }
    }
    return NULL;
}
