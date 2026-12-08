#include "spell.h"
#include "typecheck_internal.h"

// 型そのものの道具: 型の比較・表示・変換と、グローバル変数の型表。

Type ty_int = { TY_INT, NULL };
Type ty_inf = { TY_INF, NULL };
Type ty_char = { TY_CHAR, NULL };
Type ty_array = { TY_ARRAY, NULL };
Type ty_unknown = { TY_UNKNOWN, NULL };
Type ty_void = { TY_VOID, NULL };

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
        // アドレスの実体は int なので、緩い比較では int と互換とする
        // （step 97）。`int` の変数へアドレスを代入する・その逆を許し、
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

static char* type_text_write(Type* type, char* p) {
    switch (type->kind) {
        case TY_INT:
            p += sprintf(p, "int");
            break;
        case TY_INF:
            p += sprintf(p, "inf");
            break;
        case TY_CHAR:
            p += sprintf(p, "char");
            break;
        case TY_ARRAY:
            p += sprintf(p, "[");
            p = type_text_write(type->elem, p);
            p += sprintf(p, "]");
            break;
        case TY_TUPLE:
            p += sprintf(p, "(");
            for (int i = 0; i < type->count; i++) {
                if (i > 0) {
                    p += sprintf(p, ", ");
                }
                p = type_text_write(type->elems[i], p);
            }
            if (type->count == 1) {
                p += sprintf(p, ",");
            }
            p += sprintf(p, ")");
            break;
        case TY_UNKNOWN:
            p += sprintf(p, "unknown");
            break;
        case TY_VOID:
            p += sprintf(p, "void");
            break;
        case TY_CLASS:
            p += sprintf(p, "%.*s", type->klass->len, type->klass->name);
            if (type->targ_count > 0) {
                p += sprintf(p, "<");
                for (int i = 0; i < type->targ_count; i++) {
                    if (i > 0) {
                        p += sprintf(p, ", ");
                    }
                    p = type_text_write(type->targs[i], p);
                }
                p += sprintf(p, ">");
            }
            break;
        case TY_VAR:
            p += sprintf(p, "%.*s", type->len, type->name);
            break;
        case TY_ADDR:
            p += sprintf(p, "&");
            p = type_text_write(type->elem ? type->elem : &ty_unknown, p);
            break;
        case TY_FUNC:
            p += sprintf(p, "fn(");
            for (int i = 0; i < type->func_nparams; i++) {
                if (i > 0) {
                    p += sprintf(p, ", ");
                }
                p = type_text_write(type->func_params[i] ? type->func_params[i] : &ty_unknown, p);
            }
            p += sprintf(p, ") -> ");
            p = type_text_write(type->func_ret ? type->func_ret : &ty_unknown, p);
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
    type_text_write(type, buf);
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

// タプル型（step 157）。要素型の並びは複製して持つ（呼び出し側の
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

// `&` の結果の型（step 97）。elem は指す先の型、不明なら NULL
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
    for (int i = 0; i < nparams && i < 6; i++) {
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
                }
                return nt;
            }
            return t;
        case TY_FUNC: {
            Type* nt = calloc(1, sizeof(Type));
            nt->kind = TY_FUNC;
            nt->func_nparams = t->func_nparams;
            for (int i = 0; i < t->func_nparams; i++) {
                nt->func_params[i] = subst_type_rec(t->func_params[i], tmpl, targs);
            }
            nt->func_ret = subst_type_rec(t->func_ret, tmpl, targs);
            return nt;
        }
        default:
            return t;
    }
}

// 型パラメータの置換。最上位の結果が素の char になった場合は int に
// 正規化する（step 104）: 型パラメータ T が [char] の要素として
// 使われる位置では要素の格納形式のまま残るが、T 自体が値の位置
// （引数・戻り値・フィールド）に現れる場合は、要素を読むときと
// 同じく int の値として扱う。配列の中の置換は再帰本体が担い、
// [char] の形は崩さない
Type* subst_type(Type* t, Class* tmpl, Type* targs[]) {
    Type* r = subst_type_rec(t, tmpl, targs);
    if (r && r->kind == TY_CHAR) {
        return &ty_int;
    }
    return r;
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
            Type* params[6];
            for (int i = 0; i < t->func_nparams && i < 6; i++) {
                params[i] = type_default_unknown(t->func_params[i]);
            }
            return func_type(params, t->func_nparams, type_default_unknown(t->func_ret));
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
        // タプルは要素ごとに注釈側を取り込む（step 157。配列と同じ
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
