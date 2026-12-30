#include "typecheck_internal.h"
#include "parse/parse_internal.h"
#include <limits.h>

bool const_index_len(Node* e, long* out) {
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

bool index_outside(long index, long len) {
    return index < -len || index >= len;
}

static bool index_span(Node* access, Node* index, long* start, long* end) {
    Token* bracket = access->tok;
    Token* tok = index->tok;
    if (!tok_in_src(bracket) || bracket->len != 1 || bracket->str[0] != '['
            || !tok_in_src(tok) || tok->len <= 0) {
        return false;
    }
    *start = (long)((uintptr_t)tok->str - (uintptr_t)src);
    *end = *start + tok->len;
    return true;
}

void warn_index(Node* access, Node* index, long value, long len,
                const long* iteration) {
    long start, end;
    if (!index_span(access, index, &start, &end)) {
        return;
    }
    if (iteration) {
        error_at(start, end,
            "ループ変数が%ldのとき、添え字%ldは長さ%ldの範囲外です", *iteration, value, len);
    } else {
        error_at(start, end, "添え字%ldは長さ%ldの範囲外です", value, len);
    }
}

// ---- affine 形式の基盤 ----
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

void aff_const(AffForm* f, long c) {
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
static bool rp_read_form(Node* e, AffForm* out);

static bool aff_expr(Node* e, AffForm* out, bool reads) {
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
        if (reads && base && base->kind == ND_ASSIGN && base->proof_safe_capture) {
            base = base->right_child;
        }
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
            if (!aff_expr(e->left_child, &l, reads)
                    || !aff_expr(e->right_child, &r, reads)) {
                return false;
            }
            return aff_combine(out, &l, &r, e->op.binop == OP_ADD ? 1 : -1);
        }
        if (e->op.binop == OP_MUL) {
            // 定数倍だけを扱う
            AffForm l, r;
            if (!aff_expr(e->left_child, &l, reads)
                    || !aff_expr(e->right_child, &r, reads)) {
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
    case ND_INDEX:
        return reads && rp_read_form(e, out);
    case ND_COPY:
        return aff_expr(e->left_child, out, reads);
    default:
        return false;
    }
}

bool aff_form_of_expr(Node* e, AffForm* out) {
    return aff_expr(e, out, false);
}

// ---- ループ変数の値域証明 ----
//
// 範囲ループ（添え字反復へ特殊化された形）の本体にある添え字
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

// An opaque atom is the signed runtime value of an affine expression modulo
// 2^64. Its underlying form keeps the original value dependencies.
enum { RP_WRAPPED_ATOM = 2 };
static AffForm* rp_wrapped_forms;
static int rp_wrapped_count, rp_wrapped_cap;

// A checked read denotes the same value until a dependency is changed.
// Keep the array key separate from the (possibly wrapping) index expression.
enum { RP_READ_ATOM = 3 };
typedef struct {
    RpKey array;
    AffForm index;
} RpRead;
static RpRead* rp_reads;
static int rp_read_count, rp_read_cap;

static bool rp_safe_read_slot(Node* base);

static bool rp_read_form(Node* e, AffForm* out) {
    Node* base = e->left_child;
    AffForm index;
    if (!e->type || e->type->kind != TY_INT || !base || !base->type
            || base->type->kind != TY_ARRAY
            || !rp_safe_read_slot(base)
            || !aff_expr(e->right_child, &index, true)) {
        return false;
    }
    RpKey key = rp_key_of_node(base);
    int slot = 0;
    for (; slot < rp_read_count; slot++) {
        if (rp_key_eq(&rp_reads[slot].array, &key) && aff_eq(&rp_reads[slot].index, &index)) {
            break;
        }
    }
    if (slot == rp_read_count) {
        if (slot == rp_read_cap) {
            rp_read_cap = slot ? slot * 2 : 16;
            rp_reads = realloc(rp_reads, sizeof(RpRead) * rp_read_cap);
        }
        rp_reads[rp_read_count++] = (RpRead){key, index};
    }
    aff_const(out, 0);
    return aff_add_term(out, &(AffAtom){.kind = RP_READ_ATOM, .off = slot}, 1);
}

static bool rp_value_form(AffForm* out, const AffForm* raw) {
    if (raw->n == 0 || (raw->n == 1 && raw->c == 0 && raw->coeff[0] == 1)) {
        *out = *raw;
        return true;
    }
    int slot = 0;
    while (slot < rp_wrapped_count && !aff_eq(raw, &rp_wrapped_forms[slot])) {
        slot++;
    }
    if (slot == rp_wrapped_count) {
        if (slot == rp_wrapped_cap) {
            rp_wrapped_cap = slot ? slot * 2 : 16;
            rp_wrapped_forms = realloc(rp_wrapped_forms, sizeof(AffForm) * rp_wrapped_cap);
        }
        rp_wrapped_forms[rp_wrapped_count++] = *raw;
    }
    aff_const(out, 0);
    return aff_add_term(out, &(AffAtom){.kind = RP_WRAPPED_ATOM, .off = slot}, 1);
}

static bool rp_form_mentions_atom(const AffForm* f, const AffAtom* at) {
    if (aff_mentions(f, at)) {
        return true;
    }
    for (int i = 0; i < f->n; i++) {
        AffAtom atom = f->atoms[i];
        if (atom.kind == RP_WRAPPED_ATOM
                && rp_form_mentions_atom(&rp_wrapped_forms[atom.off], at)) {
            return true;
        }
        if (atom.kind == RP_READ_ATOM) {
            RpRead* read = &rp_reads[atom.off];
            AffAtom length = rp_len_atom(&read->array);
            if (aff_atom_eq(&length, at) || rp_form_mentions_atom(&read->index, at)) {
                return true;
            }
        }
    }
    return false;
}

static bool rp_form_mentions_key(const AffForm* f, const RpKey* k) {
    AffAtom va = rp_var_atom(k);
    AffAtom la = rp_len_atom(k);
    return rp_form_mentions_atom(f, &va) || rp_form_mentions_atom(f, &la);
}

static bool rp_call_may_write_global(const RpKey* key);

static bool rp_form_mentions_call_writable_global(const AffForm* f) {
    for (int i = 0; i < f->n; i++) {
        const AffAtom* at = &f->atoms[i];
        RpKey key = {.global = at->global, .name = at->name, .nlen = at->nlen};
        if ((at->global && rp_call_may_write_global(&key)) || (at->kind == RP_WRAPPED_ATOM
                && rp_form_mentions_call_writable_global(&rp_wrapped_forms[at->off]))) {
            return true;
        }
    }
    return false;
}

enum {
    RP_REMAINDER = 2, RP_GE, RP_WRAP, RP_ELEMENT, RP_NE,
    RP_COLLECTION, RP_NONEMPTY, RP_DSU_COUNT, RP_ROW_COUNT,
    RP_TUPLE_VALUE, RP_TUPLE_CAPTURE,
};
static const AffAtom rp_element_value = {.kind = AFF_VAR, .off = -1};

typedef struct {
    RpKey key;
    int kind;   // 等式、剰余の除数、不等式、または巻き戻りを含む等式
    AffForm form;
    unsigned components; // bounded integer components of a tuple
    bool clamped; // LEN = max(0, form), using the runtime int count
} RpFact;

// 事実は追加後に書き換えないので、集合どうしは参照を共有する。
// sig は事実が言及する変数の指紋で、大半の事実を本体を読まずに飛ばす
typedef struct {
    int refs;
    RpFact fact;
} RpShared;

typedef struct {
    uint64_t sig;
    RpShared* shared;
} RpRef;

typedef struct {
    RpRef* v;
    int n;
    int cap;
    bool unreachable;
} RpFacts;

#define RP_SIG_GLOBAL (1ull << 63) // グローバルを言及する
#define RP_SIG_EFFECT (1ull << 62) // 変数への書き込み以外の効果でも壊れうる
#define RP_SIG_GE (1ull << 61)     // RP_GE
#define RP_SIG_KEY_BITS 61

static const RpFact* rp_fact_at(const RpFacts* fs, int i) {
    return &fs->v[i].shared->fact;
}

static uint32_t rp_key_hash(bool global, int off, const char* name, int nlen) {
    uint32_t h = (uint32_t)off;
    if (global) {
        h = 2166136261u;
        for (int i = 0; i < nlen; i++) {
            h = (h ^ (unsigned char)name[i]) * 16777619u;
        }
    }
    return h;
}

static uint64_t rp_key_bit(bool global, int off, const char* name, int nlen) {
    return 1ull << (rp_key_hash(global, off, name, nlen) % RP_SIG_KEY_BITS);
}

// 不等式の候補を絞るためのキー。衝突した場合は従来どおり式を比較する
static const void* rp_ge_key(const AffForm* f) {
    uint64_t h = (uint64_t)f->c;
    for (int i = 0; i < f->n; i++) {
        const AffAtom* a = &f->atoms[i];
        h = h * 1099511628211ull ^ rp_key_hash(a->global, a->off, a->name, a->nlen);
        h = h * 1099511628211ull ^ (unsigned)a->kind;
        h = h * 1099511628211ull ^ (uint64_t)f->coeff[i];
    }
    return (const void*)(uintptr_t)(h | 1);
}

// 解析中の関数で、これまでに何かの事実が言及した変数。減らさないので、
// ここに無い変数の事実はどの集合にもなく、全件の走査を省ける
static PtrMap rp_mentioned_locals;
static StrMap rp_mentioned_globals;
static PtrMap rp_seen_inequalities;
static uint64_t rp_mentioned_sig; // これまでの事実の指紋の和

static void rp_note_key(bool global, int off, const char* name, int nlen) {
    if (global) {
        str_map_put(&rp_mentioned_globals, name, nlen, &rp_mentioned_sig);
    } else {
        ptr_map_put(&rp_mentioned_locals, (const void*)((intptr_t)off * 2 + 1), &rp_mentioned_sig);
    }
}

static bool rp_key_mentioned(const RpKey* key) {
    return key->global
        ? str_map_get(&rp_mentioned_globals, key->name, key->nlen) != NULL
        : ptr_map_get(&rp_mentioned_locals, (const void*)((intptr_t)key->off * 2 + 1)) != NULL;
}

static void rp_note_form(const AffForm* f) {
    for (int i = 0; i < f->n; i++) {
        const AffAtom* at = &f->atoms[i];
        if (at->kind == RP_WRAPPED_ATOM) {
            rp_note_form(&rp_wrapped_forms[at->off]);
        } else if (at->kind == RP_READ_ATOM) {
            const RpKey* array = &rp_reads[at->off].array;
            rp_note_key(array->global, array->off, array->name, array->nlen);
            rp_note_form(&rp_reads[at->off].index);
        } else {
            rp_note_key(at->global, at->off, at->name, at->nlen);
        }
    }
}

static void rp_reset_mentions(void) {
    ptr_map_free(&rp_mentioned_locals);
    str_map_free(&rp_mentioned_globals);
    ptr_map_free(&rp_seen_inequalities);
    rp_mentioned_sig = 0;
}

static uint64_t rp_form_sig(const AffForm* f) {
    uint64_t sig = 0;
    for (int i = 0; i < f->n; i++) {
        const AffAtom* at = &f->atoms[i];
        if (at->kind == RP_WRAPPED_ATOM) {
            sig |= RP_SIG_EFFECT | rp_form_sig(&rp_wrapped_forms[at->off]);
        } else if (at->kind == RP_READ_ATOM) {
            const RpKey* array = &rp_reads[at->off].array;
            sig |= RP_SIG_EFFECT | rp_key_bit(array->global, array->off, array->name, array->nlen)
                | (array->global ? RP_SIG_GLOBAL : 0) | rp_form_sig(&rp_reads[at->off].index);
        } else {
            sig |= rp_key_bit(at->global, at->off, at->name, at->nlen)
                | (at->global ? RP_SIG_GLOBAL : 0);
        }
    }
    return sig;
}

static uint64_t rp_fact_sig(const RpFact* fact) {
    uint64_t sig = rp_form_sig(&fact->form) | (fact->key.global ? RP_SIG_GLOBAL : 0);
    if (fact->kind == RP_GE) {
        return sig | RP_SIG_GE;
    }
    if (fact->kind == RP_ROW_COUNT || fact->kind == RP_ELEMENT || fact->kind == RP_TUPLE_CAPTURE
            || fact->kind == RP_DSU_COUNT) {
        sig |= RP_SIG_EFFECT;
    }
    return sig | rp_key_bit(fact->key.global, fact->key.off, fact->key.name, fact->key.nlen);
}

static void rp_facts_init(RpFacts* fs) {
    fs->v = NULL;
    fs->n = 0;
    fs->cap = 0;
    fs->unreachable = false;
}

static void rp_fact_release(RpShared* shared) {
    if (--shared->refs == 0) {
        free(shared);
    }
}

// 先頭の n 件だけ残す
static void rp_facts_truncate(RpFacts* fs, int n) {
    while (fs->n > n) {
        rp_fact_release(fs->v[--fs->n].shared);
    }
}

static void rp_facts_dispose(RpFacts* fs) {
    rp_facts_truncate(fs, 0);
    free(fs->v);
    rp_facts_init(fs);
}

static void rp_facts_copy(RpFacts* dst, const RpFacts* src) {
    rp_facts_init(dst);
    dst->unreachable = src->unreachable;
    if (src->n > 0) {
        dst->v = malloc(sizeof(RpRef) * src->n);
        memcpy(dst->v, src->v, sizeof(RpRef) * src->n);
        dst->n = src->n;
        dst->cap = src->n;
        for (int i = 0; i < src->n; i++) {
            dst->v[i].shared->refs++;
        }
    }
}

static int rp_facts_find(const RpFacts* fs, const RpKey* key, int kind) {
    if (kind != RP_GE && !rp_key_mentioned(key)) {
        return -1;
    }
    uint64_t bit = kind == RP_GE ? RP_SIG_GE : rp_key_bit(key->global, key->off, key->name, key->nlen);
    for (int i = 0; i < fs->n; i++) {
        if ((fs->v[i].sig & bit) && rp_fact_at(fs, i)->kind == kind
                && rp_key_eq(&rp_fact_at(fs, i)->key, key)) {
            return i;
        }
    }
    return -1;
}

static void rp_facts_remove_at(RpFacts* fs, int idx) {
    rp_fact_release(fs->v[idx].shared);
    memmove(&fs->v[idx], &fs->v[idx + 1], sizeof(RpRef) * (fs->n - idx - 1));
    fs->n--;
}

static void rp_facts_push(RpFacts* fs, RpRef ref) {
    if (fs->n >= fs->cap) {
        fs->cap = fs->cap ? fs->cap * 2 : 16;
        fs->v = realloc(fs->v, sizeof(RpRef) * fs->cap);
    }
    fs->v[fs->n++] = ref;
}

// src の i 番目を、複製せずに共有して足す
static void rp_facts_share(RpFacts* fs, const RpFacts* src, int i) {
    RpRef ref = src->v[i];
    ref.shared->refs++;
    rp_facts_push(fs, ref);
}

static void rp_facts_add(RpFacts* fs, const RpFact* fact) {
    RpShared* shared = malloc(sizeof(RpShared));
    shared->refs = 1;
    shared->fact = *fact;
    if (fact->kind == RP_GE) {
        ptr_map_put(&rp_seen_inequalities, rp_ge_key(&fact->form), &rp_seen_inequalities);
    } else {
        rp_note_key(fact->key.global, fact->key.off, fact->key.name, fact->key.nlen);
    }
    rp_note_form(&fact->form);
    uint64_t sig = rp_fact_sig(fact);
    rp_mentioned_sig |= sig;
    rp_facts_push(fs, (RpRef){sig, shared});
}

static bool rp_fact_matches(const RpFact* a, const RpFact* b) {
    return a->kind == b->kind && a->clamped == b->clamped
        && a->components == b->components
        && (a->kind == RP_GE || rp_key_eq(&a->key, &b->key))
        && aff_eq(&a->form, &b->form);
}

// [from, to) で fact と一致する事実の位置（なければ -1）
static int rp_facts_match(const RpFacts* fs, const RpFact* fact, uint64_t sig, int from, int to) {
    for (int i = from; i < to; i++) {
        if (fs->v[i].sig == sig && rp_fact_matches(rp_fact_at(fs, i), fact)) {
            return i;
        }
    }
    return -1;
}

static bool rp_facts_has(const RpFacts* fs, const RpFact* fact) {
    if (fact->kind == RP_GE ? !ptr_map_get(&rp_seen_inequalities, rp_ge_key(&fact->form))
            : !rp_key_mentioned(&fact->key)) {
        return false;
    }
    return rp_facts_match(fs, fact, rp_fact_sig(fact), 0, fs->n) >= 0;
}

static void rp_assume_ge(RpFacts* fs, const AffForm* a, const AffForm* b, bool strict) {
    RpFact fact = {.kind = RP_GE};
    if (aff_combine(&fact.form, a, b, -1)
            && (!strict || aff_combine(&fact.form, &fact.form, &(AffForm){.c = 1}, -1))
            && fact.form.n > 0 && !rp_facts_has(fs, &fact)) {
        rp_facts_add(fs, &fact);
    }
}

// 事実を登録する。自変数の原子を言及する形式は、自己参照の
// 等式になってしまうため登録しない（落とす）
static void rp_facts_set(RpFacts* fs, const RpKey* key, int kind, const AffForm* form,
                         bool clamped) {
    int idx = rp_facts_find(fs, key, kind);
    if (idx >= 0) {
        rp_facts_remove_at(fs, idx);
    }
    if (rp_form_mentions_key(form, key)) {
        return;
    }
    rp_facts_add(fs, &(RpFact){.key = *key, .kind = kind, .form = *form, .clamped = clamped});
}

// 変数への書き込みで壊れる事実を落とす（その変数の VAL / LEN と、
// その変数の原子を言及する全ての事実）
static void rp_facts_drop_key(RpFacts* fs, const RpKey* key) {
    if (!rp_key_mentioned(key)) {
        return;
    }
    uint64_t bit = rp_key_bit(key->global, key->off, key->name, key->nlen);
    for (int i = fs->n - 1; i >= 0; i--) {
        if (!(fs->v[i].sig & bit)) {
            continue;
        }
        const RpFact* fact = rp_fact_at(fs, i);
        if ((fact->kind != RP_GE && rp_key_eq(&fact->key, key))
                || rp_form_mentions_key(&fact->form, key)) {
            rp_facts_remove_at(fs, i);
        }
    }
}

// 長さだけが変わる場合（append）に、LEN と LEN 原子への言及を落とす
static void rp_facts_drop_len(RpFacts* fs, const RpKey* key) {
    if (!rp_key_mentioned(key)) {
        return;
    }
    AffAtom la = rp_len_atom(key);
    uint64_t bit = rp_key_bit(key->global, key->off, key->name, key->nlen);
    for (int i = fs->n - 1; i >= 0; i--) {
        if (!(fs->v[i].sig & bit)) {
            continue;
        }
        const RpFact* fact = rp_fact_at(fs, i);
        if (((fact->kind == AFF_LEN || fact->kind == RP_ELEMENT
                     || fact->kind == RP_NONEMPTY || fact->kind == RP_ROW_COUNT
                     || fact->kind == RP_TUPLE_CAPTURE)
                && rp_key_eq(&fact->key, key))
                || rp_form_mentions_atom(&fact->form, &la)) {
            rp_facts_remove_at(fs, i);
        }
    }
}

// 利用者定義関数の呼び出しで壊れる事実を落とす（グローバルの
// VAL / LEN と、グローバルの原子を言及する全ての事実）
static void rp_facts_drop_globals(RpFacts* fs) {
    if (!(rp_mentioned_sig & RP_SIG_GLOBAL)) {
        return;
    }
    for (int i = fs->n - 1; i >= 0; i--) {
        if (!(fs->v[i].sig & RP_SIG_GLOBAL)) {
            continue;
        }
        const RpFact* fact = rp_fact_at(fs, i);
        if ((fact->key.global && rp_call_may_write_global(&fact->key))
                || rp_form_mentions_call_writable_global(&fact->form)) {
            rp_facts_remove_at(fs, i);
        }
    }
}

// 分岐の合流: 両方に同じ形で残っている事実だけを残す
static void rp_facts_meet(RpFacts* out, const RpFacts* a, const RpFacts* b) {
    if (a->unreachable || b->unreachable) {
        rp_facts_copy(out, a->unreachable ? b : a);
        return;
    }
    rp_facts_init(out);
    // 両者は共通の集合から作るので並びがほぼ同じ。直前に一致した次の位置から探す
    int next = 0;
    for (int i = 0; i < a->n; i++) {
        const RpFact* fact = rp_fact_at(a, i);
        int j = rp_facts_match(b, fact, a->v[i].sig, next, b->n);
        if (j < 0) {
            j = rp_facts_match(b, fact, a->v[i].sig, 0, next < b->n ? next : b->n);
        }
        if (j >= 0) {
            rp_facts_share(out, a, i);
            next = j + 1;
        }
    }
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
// 同じに扱う。drop の汚染解析は解放の可否のためのもので、
// こちらは事実の無効化専用に別に持つ（実行順も後段解析の方が先）
static RpKeySet rp_escaped;
static RpKeySet rp_other_globals;
static bool rp_main_addressable;
static bool rp_in_main;

static bool rp_call_may_write_global(const RpKey* key) {
    return !rp_in_main || rp_main_addressable
        || rp_keyset_has(&rp_other_globals, key) || rp_keyset_has(&rp_escaped, key);
}
static int rp_param_bytes;
static const Function* rp_function;
static int rp_solving_loop;

static bool rp_rw_key(const RpKey* key) {
    int i = key->global ? -1 : layout_param_index(key->off);
    return i >= 0 && i < rp_function->nparams && i < MAX_PARAMS
        && rp_function->param_borrow[i] == BORROW_RW;
}

static bool rp_aliasable_slot(Node* node) {
    if (node && node->kind == ND_LVAR) {
        RpKey key = rp_key_of_node(node);
        return rp_rw_key(&key);
    }
    if (node && node->kind == ND_GVAR) {
        for (int i = 0; i < rp_function->nparams && i < MAX_PARAMS; i++) {
            if (rp_function->param_borrow[i] == BORROW_RW) {
                return true;
            }
        }
    }
    return false;
}

static bool rp_safe_read_slot(Node* base) {
    // Even a read-only parameter can refer to an array that is also
    // reachable through a writable argument or a global.
    if (base->kind == ND_LVAR) {
        int i = layout_param_index(base->offset);
        return i < 0 || i >= rp_function->nparams;
    }
    return base->kind == ND_GVAR && !rp_aliasable_slot(base);
}

static bool rp_indirect_place(Node* node) {
    while (node && (node->kind == ND_INDEX || node->kind == ND_MEMBER)) {
        node = node->left_child;
    }
    return node && (node->kind == ND_CAPVAR
        || (node->kind == ND_UNARY && node->op.unop == OP_DEREF));
}

static bool rp_takes_address(const Node* e) {
    return (e->kind == ND_UNARY && e->op.unop == OP_ADDR)
        || (e->kind == ND_RANGESUM && e->val == 4); // 区間和の rw 借用形
}

static bool rp_is_main(const Function* fn) {
    return fn && !fn->klass && !fn->is_lambda && fn->len == 4 && !memcmp(fn->name, "main", 4);
}

static void rp_scan_references(Node* e, bool entry, bool escapes) {
    if (!e) {
        return;
    }
    if (e->kind == ND_LAMBDA) {
        if (escapes) {
            for (const Capture* cap = e->captures; cap; cap = cap->next) {
                if (!cap->src_is_env) {
                    RpKey key = {.off = cap->src_offset};
                    rp_keyset_add(&rp_escaped, &key);
                }
            }
        }
        rp_scan_references(e->next, entry, escapes);
        return;
    }
    if (!escapes) {
        if (!entry && e->kind == ND_GVAR) {
            RpKey key = rp_key_of_node(e);
            rp_keyset_add(&rp_other_globals, &key);
        }
        if ((e->kind == ND_FUNCALL || e->kind == ND_FUNCREF)
                && (rp_is_main(e->func) || (e->name && e->len == 4 && !memcmp(e->name, "main", 4)))) {
            rp_main_addressable = true;
        }
    } else if (rp_takes_address(e)) {
        Node* root = place_root(e->left_child);
        if (root && (root->kind == ND_LVAR || root->kind == ND_GVAR)) {
            RpKey k = rp_key_of_node(root);
            rp_keyset_add(&rp_escaped, &k);
        }
    }
    rp_scan_references(e->left_child, entry, escapes);
    rp_scan_references(e->right_child, entry, escapes);
    rp_scan_references(e->cond, entry, escapes);
    rp_scan_references(e->then, entry, escapes);
    rp_scan_references(e->els, entry, escapes);
    rp_scan_references(e->init, entry, escapes);
    rp_scan_references(e->inc, entry, escapes);
    rp_scan_references(e->body, entry, escapes);
    rp_scan_references(e->args, entry, escapes);
    rp_scan_references(e->named_args, entry, escapes);
    rp_scan_references(e->drop_frees, entry, escapes);
    rp_scan_references(e->next, entry, escapes);
}

// ---- 式の副作用の要約（証明の無効化と、文内での証明の抑止に使う） ----
#define RP_MAX_TOUCH 32
typedef struct {
    bool has_continue;
    bool has_break;
    bool changes_dsu_length;
    int loop_depth;
    bool writes_array_slots; // rw の配列スロットと別名になりうる書き込み
    bool writes_places;   // 要素やフィールドの付け替えを含む
    bool clear_all;       // デリファレンスへの書き込み等、対象を特定できない変更
    bool drops_globals;   // 利用者定義関数の呼び出し（グローバルが変わりうる）
    RpKey vars[RP_MAX_TOUCH];   // 値・長さとも変わりうる変数
    int nvars;
    RpKey lens[RP_MAX_TOUCH];   // 長さだけ変わりうる変数（append の根）
    int nlens;
    bool writes_unknown_elements;
    RpKey elements[RP_MAX_TOUCH];
    int nelements;
} RpEffects;

static void rp_touch(RpEffects* eff, RpKey* arr, int* n, const RpKey* key) {
    for (int i = 0; i < *n; i++) {
        if (rp_key_eq(&arr[i], key)) {
            return;
        }
    }
    if (*n < RP_MAX_TOUCH) {
        arr[(*n)++] = *key;
    } else {
        eff->clear_all = true;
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

// 式の中に関数値（ラムダ・関数参照）が現れるか。prelude の関数へ
// コールバックとして渡ると、利用者のコードが呼ばれるため
static bool rp_has_fnvalue(Node* e) {
    if (!e || e->kind == ND_LAMBDA) {
        return e && e->kind == ND_LAMBDA;
    }
    if (e->kind == ND_FUNCREF || (e->type && e->type->kind == TY_FUNC)) {
        return true;
    }
    return rp_has_fnvalue(e->left_child) || rp_has_fnvalue(e->right_child)
        || rp_has_fnvalue(e->cond) || rp_has_fnvalue(e->then)
        || rp_has_fnvalue(e->els) || rp_has_fnvalue(e->init)
        || rp_has_fnvalue(e->inc) || rp_has_fnvalue(e->body)
        || rp_has_fnvalue(e->args) || rp_has_fnvalue(e->drop_frees);
}

// prelude のジェネリック処理は、容器に入った関数値やクラスの
// 比較などを呼ぶ場合もある。参照や型不明の値を渡す形も保守的に扱う。
static bool rp_may_dispatch(const Type* type) {
    if (!type) {
        return true;
    }
    switch (type->kind) {
    case TY_ARRAY:
        return rp_may_dispatch(type->elem);
    case TY_TUPLE:
        for (int i = 0; i < type->count; i++) {
            if (rp_may_dispatch(type->elems[i])) {
                return true;
            }
        }
        return false;
    case TY_CLASS:
        // prelude の str と DSU は整数配列を保持し、利用者の
        // コールバックを保持しない。解決先が prelude の場合だけ使う。
        return !is_str_type((Type*)type)
            && !class_has_lang(type->klass, "dsu");
    case TY_FUNC:
    case TY_UNKNOWN:
    case TY_ADDR:
    case TY_VAR:
        return true;
    default:
        return false;
    }
}

// Dict<int,int> の探索と Deque<int> の拡張はファクトリを呼びうる。
// prelude から他の int ファクトリは供給されない。利用者側の関数値が
// すべて prelude の zero_int だと確認できる場合だけ、効果を絞る。
static bool rp_only_zero_int_factory;

static bool rp_zero_int_refs(Node* e) {
    for (; e; e = e->next) {
        if (e->kind == ND_LAMBDA
                || ((e->kind == ND_FUNCALL || e->kind == ND_MCALL || e->kind == ND_VCALL
                     || (e->kind == ND_MEMBER && e->func))
                    && e->type && e->type->kind == TY_FUNC)
                || (e->kind == ND_FUNCREF && (!e->func || !e->func->from_prelude
                     || e->func->klass || e->func->len != 8
                     || memcmp(e->func->name, "zero_int", 8)))) {
            return false;
        }
        if (!rp_zero_int_refs(e->left_child) || !rp_zero_int_refs(e->right_child)
                || !rp_zero_int_refs(e->cond) || !rp_zero_int_refs(e->then)
                || !rp_zero_int_refs(e->els) || !rp_zero_int_refs(e->init)
                || !rp_zero_int_refs(e->inc) || !rp_zero_int_refs(e->args)
                || !rp_zero_int_refs(e->body) || !rp_zero_int_refs(e->reresolve)
                || !rp_zero_int_refs(e->drop_frees)) {
            return false;
        }
    }
    return true;
}

static bool rp_named_method(const Node* e, const char* name) {
    return e && e->func && e->func->from_prelude
        && e->func->len == (int)strlen(name) && !memcmp(e->func->name, name, e->func->len);
}

static bool rp_named_method_of(const Node* call, const char* lang, const char* name) {
    const Function* fn = call->func;
    return rp_named_method(call, name) && class_has_lang(fn->klass, lang);
}

static bool rp_integer_tuple(const Type* type) {
    if (!type) {
        return false;
    }
    if (type->kind == TY_INT) {
        return true;
    }
    if (type->kind != TY_TUPLE) {
        return false;
    }
    for (int i = 0; i < type->count; i++) {
        if (!rp_integer_tuple(type->elems[i])) {
            return false;
        }
    }
    return true;
}

static bool rp_plain_array_sort(Node* call) {
    Node* base = call->left_child;
    return base && base->type && base->type->kind == TY_ARRAY && !call->args
        && rp_named_method_of(call, "array", "sort") && rp_integer_tuple(base->type->elem);
}

static bool rp_prelude_local_call(Node* e) {
    Function* fn = e->func;
    if (e->left_child && e->left_child->type && e->left_child->type->kind == TY_ARRAY
            && fn->len == 7 && !memcmp(fn->name, "__mul__", 7)) {
        // 反復は要素をコピーするだけで、要素のメソッドは呼ばない。
        return true;
    }
    if (!fn->klass) {
        return false;
    }
    Class* klass = fn->klass;
    Class* origin = klass->origin ? klass->origin : klass;
    if (e->left_child && origin->len == 9 && !memcmp(origin->name, "RangeIter", 9)) {
        return (fn->len == 12 && !memcmp(fn->name, "__has_next__", 12))
            || (fn->len == 8 && !memcmp(fn->name, "__next__", 8));
    }
    if (class_has_lang(klass, "deque")
            && klass->targ_count == 1 && klass->targs[0]->kind == TY_INT) {
        if (fn->len == 8 && (!memcmp(fn->name, "__init__", 8)
                || !memcmp(fn->name, "__bool__", 8))) {
            return true;
        }
        if (fn->len == 13 && !memcmp(fn->name, "__pop_front__", 13)) {
            return true;
        }
        return rp_only_zero_int_factory && fn->len == 13
            && !memcmp(fn->name, "__push_back__", 13);
    }
    return rp_only_zero_int_factory && class_has_lang(klass, "dict")
        && klass->targ_count == 2 && klass->targs[0]->kind == TY_INT
        && klass->targs[1]->kind == TY_INT && fn->len == 11
        && !memcmp(fn->name, "__getitem__", 11);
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
        // ホワイトリスト（副作用は保守的に扱う）と、型検査が
        // 作る prelude 呼び出し（print の __println 化、ゼロ値の
        // 工場など）だけ。codegen は名前で解決するため、こちらも
        // 名前で引き、同名の利用者定義があれば利用者側に倒す
        if (e->kind == ND_FUNCALL) {
            if (is_extern_name(e->name, e->len)) {
                return true;
            }
            bool found = false;
            bool user = false;
            for (Function* fn = fn_index_bucket(e->name, e->len); fn; fn = fn->name_next) {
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
    if (rp_prelude_local_call(e)) {
        return false;
    }
    if (e->left_child && (rp_has_fnvalue(e->left_child)
            || rp_may_dispatch(e->left_child->type))) {
        return true;
    }
    for (Node* arg = e->args; arg; arg = arg->next) {
        if (rp_has_fnvalue(arg) || rp_may_dispatch(arg->type)) {
            return true;
        }
    }
    return false;
}

static bool rp_input_call(const Node* e) {
    const Function* fn = e->func;
    if (e->kind != ND_FUNCALL || !fn || !fn->from_prelude || fn->klass) {
        return false;
    }
    static const char* const readers[] = {
        "read_int", "read_ints", "read_ints2", "read_ints_dec", "read_token",
        "read_tokens", "read_line", "read_str", "__ensure_stdin",
    };
    for (size_t i = 0; i < sizeof(readers) / sizeof(*readers); i++) {
        if (fn->len == strlen(readers[i]) && !memcmp(fn->name, readers[i], fn->len)) {
            return true;
        }
    }
    return false;
}

static void rp_scan_input_effects(RpEffects* eff) {
    static char* const state[] = {"__stdin_buf", "__stdin_len", "__stdin_pos", "__stdin_ready"};
    for (size_t i = 0; i < sizeof(state) / sizeof(*state); i++) {
        RpKey k = {.global = true, .name = state[i], .nlen = strlen(state[i])};
        rp_touch(eff, eff->vars, &eff->nvars, &k);
    }
    // prelude の入力経路から解決され得る利用者定義を考慮する。
    static char* const helpers[] = {
        "__ensure_stdin", "__spell_read_stdin_chars", "__spell_stdin_char",
        "read_int", "read_ints", "read_token", "str", "getchar",
    };
    for (size_t i = 0; i < sizeof(helpers) / sizeof(*helpers); i++) {
        Function* fn = find_callable(NULL, helpers[i], strlen(helpers[i]));
        if (fn && !fn->from_prelude) {
            eff->drops_globals = true;
        }
    }
}

static bool rp_slot(const Node* e);

static void rp_scan_expr(Node* e, RpEffects* eff);

// 引数の並び（next の連鎖）を走査する
static void rp_scan_args(Node* a, RpEffects* eff) {
    for (; a; a = a->next) {
        rp_scan_expr(a, eff);
    }
}

static void rp_scan_store(Node* target, RpEffects* eff) {
    for (Node* place = target; place && (place->kind == ND_INDEX || place->kind == ND_MEMBER);
            place = place->left_child) {
        Node* recv = place->left_child;
        if (place->kind == ND_MEMBER && recv && recv->type && recv->type->kind == TY_CLASS
                && class_has_lang(recv->type->klass, "dsu")) {
            eff->changes_dsu_length = true;
        }
    }
    if (target && target->kind != ND_LVAR && target->kind != ND_GVAR) {
        eff->writes_places = true;
        eff->writes_array_slots |= !target->type || target->type->kind == TY_ARRAY;
        if (target->kind == ND_INDEX) {
            Node* root = place_root(target);
            while (root && root->kind == ND_ASSIGN && root->no_bind_copy) {
                root = place_root(root->right_child);
            }
            if (root && (root->kind == ND_LVAR || root->kind == ND_GVAR)) {
                RpKey key = rp_key_of_node(root);
                rp_touch(eff, eff->elements, &eff->nelements, &key);
            } else {
                eff->writes_unknown_elements = true;
            }
        }
    }
}

// 入れ子の式・文を may-write として走査する。
static void rp_scan_expr(Node* e, RpEffects* eff) {
    if (!e || e->kind == ND_LAMBDA || e->constraint_debug || e->kind == ND_INPUT_CONSTRAINT) {
        return;
    }
    switch (e->kind) {
    case ND_BINOP:
        if (e->left_child->kind == ND_BOOL
                && ((e->op.binop == OP_AND && !e->left_child->val)
                    || (e->op.binop == OP_OR && e->left_child->val))) {
            return;
        }
        rp_scan_expr(e->left_child, eff);
        rp_scan_expr(e->right_child, eff);
        return;
    case ND_BREAK:
        eff->has_break |= exit_depth_of(e) > eff->loop_depth;
        return;
    case ND_CONTINUE:
        eff->has_continue |= exit_depth_of(e) > eff->loop_depth;
        return;
    case ND_CONDITIONAL:
        rp_scan_expr(e->cond, eff);
        rp_scan_expr(e->then, eff);
        rp_scan_expr(e->els, eff);
        return;
    case ND_IF:
    case ND_WHILE:
    case ND_FOR:
        rp_scan_expr(e->cond, eff);
        rp_scan_expr(e->init, eff);
        rp_scan_expr(e->inc, eff);
        eff->loop_depth += e->kind != ND_IF;
        rp_scan_expr(e->then, eff);
        eff->loop_depth -= e->kind != ND_IF;
        rp_scan_expr(e->els, eff);
        if (e->proof_array_source) {
            RpKey slot = {.off = e->complexity_iter_off};
            if (rp_touched(eff->elements, eff->nelements, &slot)
                    || rp_touched(eff->vars, eff->nvars, &slot)
                    || rp_touched(eff->lens, eff->nlens, &slot)) {
                RpKey source = rp_key_of_node(e->proof_array_source);
                rp_touch(eff, eff->elements, &eff->nelements, &source);
            }
        }
        return;
    case ND_BLOCK:
        for (Node* t = e->body; t; t = t->next) {
            rp_scan_expr(t, eff);
        }
        for (Node* t = e->drop_frees; t; t = t->next) {
            rp_scan_expr(t, eff);
        }
        return;
    case ND_MEMBER:
        if (!e->func) {
            Type* recv = e->left_child ? e->left_child->type : NULL;
            eff->changes_dsu_length |= recv && recv->kind == TY_CLASS
                && class_has_lang(recv->klass, "dsu");
            rp_scan_expr(e->left_child, eff);
            return;
        }
        // 引数なしのメソッド呼び出し
        // fall through
    case ND_FUNCALL:
    case ND_MCALL:
    case ND_VCALL:
        if (rp_plain_array_sort(e)) {
            Node* recv = e->left_child;
            Node* base = rp_takes_address(recv) ? recv->left_child : recv;
            if ((base->kind == ND_LVAR || base->kind == ND_GVAR)
                    && !rp_aliasable_slot(base)) {
                RpKey key = rp_key_of_node(base);
                rp_touch(eff, eff->elements, &eff->nelements, &key);
                return;
            }
        }
        eff->changes_dsu_length |= e->kind != ND_FUNCALL && rp_named_method_of(e, "dsu", "__init__");
        if (rp_call_is_user(e)) {
            eff->drops_globals = true;
        }
        if (e->left_child && e->left_child->type && e->left_child->type->kind == TY_CLASS) {
            // レシーバのフィールドは rw 引数と別名かもしれない。
            eff->writes_places = true;
            eff->writes_array_slots = true;
        }
        // 配列の pop は長さを縮める。slot 以外の受け手は追えないので全部捨てる
        Node* popped = e->left_child && rp_takes_address(e->left_child)
            ? e->left_child->left_child : e->left_child;
        if (rp_named_method(e, "pop") && popped && popped->type && popped->type->kind == TY_ARRAY) {
            if (rp_slot(popped) && !rp_aliasable_slot(popped)) {
                RpKey key = rp_key_of_node(popped);
                rp_touch(eff, eff->lens, &eff->nlens, &key);
            } else {
                eff->clear_all = true;
            }
        }
        if (rp_slot(e->left_child) && (rp_named_method(e, "__pop_front__")
                || rp_named_method(e, "pop_front"))) {
            RpKey key = rp_key_of_node(e->left_child);
            rp_touch(eff, eff->lens, &eff->nlens, &key);
        }
        if (rp_input_call(e)) {
            rp_scan_input_effects(eff);
        }
        rp_scan_expr(e->left_child, eff);
        rp_scan_args(e->args, eff);
        rp_scan_args(e->named_args, eff);
        return;
    case ND_MINMAX:
        if (e->func) {
            eff->drops_globals = true;
        }
        rp_scan_args(e->args, eff);
        return;
    case ND_UNARY:
    case ND_RANGESUM:
        if (rp_takes_address(e)) {
            Node* root = place_root(e->left_child);
            if (root && (root->kind == ND_LVAR || root->kind == ND_GVAR)) {
                RpKey k = rp_key_of_node(root);
                rp_touch(eff, eff->vars, &eff->nvars, &k);
            }
        }
        rp_scan_expr(e->left_child, eff);
        rp_scan_expr(e->right_child, eff);
        rp_scan_args(e->args, eff);
        return;
    case ND_APPEND: {
        eff->writes_places = true;
        eff->writes_array_slots = true;
        Node* root = place_root(e->left_child);
        if (rp_indirect_place(e->left_child) || rp_aliasable_slot(root)) {
            eff->clear_all = true;
        } else if (root && (root->kind == ND_LVAR || root->kind == ND_GVAR)) {
            if (e->left_child == root) {
                RpKey k = rp_key_of_node(root);
                rp_touch(eff, eff->lens, &eff->nlens, &k);
            }
        } else {
            eff->clear_all = true;
        }
        rp_scan_expr(e->left_child, eff);
        rp_scan_args(e->args, eff);
        return;
    }
    case ND_EXCHANGE_SLOTS: {
        eff->writes_places = true;
        eff->writes_array_slots = true;
        Node* slots[] = {e->left_child, e->right_child};
        for (int i = 0; i < 2; i++) {
            if (rp_aliasable_slot(slots[i])) {
                eff->clear_all = true;
            }
            RpKey k = rp_key_of_node(slots[i]);
            rp_touch(eff, eff->vars, &eff->nvars, &k);
            rp_touch(eff, eff->lens, &eff->nlens, &k);
        }
        return;
    }
    case ND_ASSIGN: {
        Node* t = e->left_child;
        rp_scan_store(e->reresolve ? e->reresolve : t, eff);
        if (rp_indirect_place(t) || rp_aliasable_slot(t)) {
            eff->clear_all = true;
            rp_scan_expr(t, eff);
        } else if (t && (t->kind == ND_LVAR || t->kind == ND_GVAR)) {
            RpKey k = rp_key_of_node(t);
            rp_touch(eff, eff->vars, &eff->nvars, &k);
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
        rp_scan_args(e->body, eff);
        rp_scan_args(e->args, eff);
        rp_scan_args(e->drop_frees, eff);
        return;
    }
}

static bool rp_atom_untouched(const AffAtom* at, const RpEffects* eff);

static bool rp_read_dependencies_untouched(const AffForm* form, const RpEffects* eff) {
    for (int i = 0; i < form->n; i++) {
        AffAtom atom = form->atoms[i];
        if ((atom.kind == RP_READ_ATOM && !rp_atom_untouched(&atom, eff))
                || (atom.kind == RP_WRAPPED_ATOM
                    && !rp_read_dependencies_untouched(&rp_wrapped_forms[atom.off], eff))) {
            return false;
        }
    }
    return true;
}

static void rp_apply_effects(RpFacts* facts, const RpEffects* eff) {
    if (eff->clear_all) {
        rp_facts_truncate(facts, 0);
        return;
    }
    if (eff->drops_globals) {
        rp_facts_drop_globals(facts);
        for (int i = 0; i < rp_function->nparams && i < MAX_PARAMS; i++) {
            if (rp_function->param_borrow[i] == BORROW_RW) {
                RpKey key = {.off = layout_param_offset(i)};
                rp_facts_drop_key(facts, &key);
            }
        }
        // アドレスが逃げた変数は、利用者呼び出しがポインタ経由
        // で書き換えうるため、その事実（値・長さとも）も落とす
        for (int i = 0; i < rp_escaped.n; i++) {
            rp_facts_drop_key(facts, &rp_escaped.v[i]);
        }
    }
    if (eff->changes_dsu_length || eff->drops_globals) {
        for (int i = facts->n - 1; i >= 0; i--) {
            if ((facts->v[i].sig & RP_SIG_EFFECT) && rp_fact_at(facts, i)->kind == RP_DSU_COUNT) {
                rp_facts_remove_at(facts, i);
            }
        }
    }
    if (eff->writes_places) {
        for (int i = 0; i < rp_function->nparams && i < MAX_PARAMS; i++) {
            Type* type = rp_function->param_types[i];
            if (rp_function->param_borrow[i] == BORROW_RW
                    && (!type || type->kind != TY_ARRAY || eff->writes_array_slots)) {
                RpKey key = {.off = layout_param_offset(i)};
                rp_facts_drop_key(facts, &key);
            }
        }
    }
    for (int i = 0; i < eff->nvars; i++) {
        rp_facts_drop_key(facts, &eff->vars[i]);
    }
    for (int i = 0; i < eff->nlens; i++) {
        rp_facts_drop_len(facts, &eff->lens[i]);
    }
    for (int i = (rp_mentioned_sig & RP_SIG_EFFECT) ? facts->n - 1 : -1; i >= 0; i--) {
        if (!(facts->v[i].sig & RP_SIG_EFFECT)) {
            continue;
        }
        const RpFact* fact = rp_fact_at(facts, i);
        if ((fact->kind == RP_ROW_COUNT && eff->writes_array_slots)
                || !rp_read_dependencies_untouched(&fact->form, eff)
                || ((fact->kind == RP_ELEMENT || fact->kind == RP_TUPLE_CAPTURE)
                && (eff->writes_unknown_elements
                    || (eff->writes_places && rp_rw_key(&fact->key))
                    || rp_touched(eff->elements, eff->nelements, &fact->key)))) {
            rp_facts_remove_at(facts, i);
        }
    }
}

// ---- 証明の文脈（範囲ループ1つ分） ----
typedef struct RpCtx {
    AffAtom var;        // ループ変数の原子
    RpKey var_key;
    AffForm lo, hi;     // ソースの範囲の端
    bool incl;
    bool counter;
    Node* first_read;   // Unconditional first-statement read in an inclusive range.
    bool var_stable;    // ループ変数自身が本体で書き換えられない
    const RpEffects* effects; // 利用者本体の書き込み集合
    struct RpCtx* next;
} RpCtx;

static bool rp_atom_untouched(const AffAtom* at, const RpEffects* eff);

static bool rp_atom_stable(const AffAtom* at, const RpCtx* ctx) {
    // ループ変数は毎周束縛し直される。
    return !aff_atom_eq(at, &ctx->var) && rp_atom_untouched(at, ctx->effects);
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

static int rp_hypotheses(const RpCtx* ctx, RpHyp* hyps) {
    AffForm d, one;
    aff_const(&one, 1);
    if (!aff_combine(&d, &ctx->hi, &ctx->lo, -1)) {
        return 0;
    }
    hyps[0].lo = ctx->lo;
    if (ctx->counter || !ctx->incl) {
        if (!aff_combine(&hyps[0].hi, &ctx->hi, &one, -1)) {
            return 0;
        }
        if (!aff_combine(&hyps[0].assump, &d, &one, -1)) {
            return 0;
        }
    } else {
        hyps[0].hi = ctx->hi;
        hyps[0].assump = d;
    }
    return 1;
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

static RpKey rp_atom_key(const AffAtom* at) {
    return (RpKey){at->global, at->off, at->name, at->nlen};
}

static bool rp_atom_untouched(const AffAtom* at, const RpEffects* eff) {
    if (at->kind == RP_WRAPPED_ATOM) {
        const AffForm* raw = &rp_wrapped_forms[at->off];
        for (int i = 0; i < raw->n; i++) {
            if (!rp_atom_untouched(&raw->atoms[i], eff)) {
                return false;
            }
        }
        return true;
    }
    if (at->kind == RP_READ_ATOM) {
        const RpRead* read = &rp_reads[at->off];
        AffAtom length = rp_len_atom(&read->array);
        if (!rp_atom_untouched(&length, eff) || eff->writes_unknown_elements
                || (eff->writes_places && rp_rw_key(&read->array))
                || rp_touched(eff->elements, eff->nelements, &read->array)) {
            return false;
        }
        for (int i = 0; i < read->index.n; i++) {
            if (!rp_atom_untouched(&read->index.atoms[i], eff)) {
                return false;
            }
        }
        return true;
    }
    RpKey key = rp_atom_key(at);
    bool writes_slot = at->kind == AFF_LEN ? eff->writes_array_slots : eff->writes_places;
    return !eff->clear_all
        && !(writes_slot && rp_rw_key(&key))
        && !(eff->drops_globals && ((key.global && rp_call_may_write_global(&key))
            || rp_rw_key(&key) || rp_keyset_has(&rp_escaped, &key)))
        && !rp_touched(eff->vars, eff->nvars, &key)
        && !(at->kind == AFF_LEN && rp_touched(eff->lens, eff->nlens, &key));
}

// 配列には要素だけでなくヘッダもある。int の add/sub/mul の
// affine 形式は 2^64 を法として一致するので、形式全体が signed
// int に収まれば、実行時の値と数学的な値は一致する。
static bool rp_fits_int(const AffForm* form) {
    __int128 lo = form->c;
    __int128 hi = form->c;
    for (int i = 0; i < form->n; i++) {
        bool len = form->atoms[i].kind == AFF_LEN;
        long min = len ? 0 : LONG_MIN;
        long max = len ? LONG_MAX - layout_array_header_bytes() : LONG_MAX;
        long k = form->coeff[i];
        lo += (__int128)k * (k > 0 ? min : max);
        hi += (__int128)k * (k > 0 ? max : min);
    }
    return lo >= LONG_MIN && hi <= LONG_MAX;
}

#define RP_EXPANSION_LIMIT 16

// 地点の等式を再帰的に展開する。境界の場合、元の原子が入口
// から安定していることは呼び出し側で確認する。
static bool rp_expand(AffForm* out, const AffForm* form, const RpFacts* facts,
                      const RpEffects* guard, const AffAtom* keep, int* budget) {
    aff_const(out, form->c);
    for (int i = 0; i < form->n; i++) {
        const AffAtom* at = &form->atoms[i];
        if (!rp_atom_untouched(at, guard)) {
            return false;
        }
        RpKey key = rp_atom_key(at);
        int fi = at->kind >= RP_WRAPPED_ATOM || (keep && aff_atom_eq(at, keep))
            ? -1 : rp_facts_find(facts, &key, at->kind);
        if (fi < 0 || rp_fact_at(facts, fi)->clamped) {
            if (!aff_add_term(out, at, form->coeff[i])) {
                return false;
            }
            continue;
        }
        AffForm sub;
        // 循環も予算切れとして失敗する。
        if (--*budget < 0
                || !rp_expand(&sub, &rp_fact_at(facts, fi)->form, facts, guard, keep, budget)
                || !aff_scale(&sub, form->coeff[i])
                || !aff_combine(out, out, &sub, 1)) {
            return false;
        }
    }
    return true;
}

static const AffForm* rp_clamped_count(const AffForm* len, const RpFacts* facts,
                                       const RpEffects* guard) {
    if (len->n != 1 || len->c != 0 || len->coeff[0] != 1
            || len->atoms[0].kind != AFF_LEN
            || !rp_atom_untouched(&len->atoms[0], guard)) {
        return NULL;
    }
    RpKey key = rp_atom_key(&len->atoms[0]);
    int fi = rp_facts_find(facts, &key, 1);
    if (fi < 0 || !rp_fact_at(facts, fi)->clamped) {
        return NULL;
    }
    const AffForm* count = &rp_fact_at(facts, fi)->form;
    for (int i = 0; i < count->n; i++) {
        if (!rp_atom_untouched(&count->atoms[i], guard)) {
            return NULL;
        }
    }
    return count;
}

// 0..hi の排他反復が実行されるとき hi > 0。生成長 hi が
// max(0, n) なら n = hi であり、ヘッダの分だけ LONG_MAX より
// 小さい。同じ生成式、またはそこから安全な定数加算だけを扱う。
static bool rp_clamped_upper(const AffForm* hi, const AffForm* len,
                             const AffForm* rest, const RpFacts* facts,
                             const RpEffects* guard) {
    const AffForm* dst = rp_clamped_count(len, facts, guard);
    if (!dst) {
        return false;
    }
    AffForm expanded_dst;
    int budget = RP_EXPANSION_LIMIT;
    if (!rp_expand(&expanded_dst, dst, facts, guard, NULL, &budget)) {
        return false;
    }
    dst = &expanded_dst;
    const AffForm* src = rp_clamped_count(hi, facts, guard);
    if (!src) {
        // max(0, hi) >= hi。hi 自体が正確なのは確認済み。
        return rest->n == 0 && rest->c <= 0 && aff_eq(dst, hi);
    }
    if (rest->n != 0) {
        return false;
    }
    if (aff_eq(src, dst)) {
        return rest->c <= 0;
    }
    if (src->n != 1 || src->coeff[0] != 1 || src->c != 0
            || dst->n != 1 || dst->coeff[0] != 1
            || !aff_atom_eq(&src->atoms[0], &dst->atoms[0])) {
        return false;
    }
    return dst->c >= 0 && dst->c <= layout_array_header_bytes() && rest->c <= dst->c;
}

// 反復変数を係数の符号に応じた端点で置換する。
static bool rp_endpoints(const AffForm* f, const AffAtom* iter, const RpHyp* hyp,
                         AffForm* lo, AffForm* hi) {
    *lo = *hi = *f;
    if (!iter) {
        return true;
    }
    for (int i = 0; i < f->n; i++) {
        if (aff_atom_eq(&f->atoms[i], iter)) {
            long k = f->coeff[i];
            return aff_add_term(lo, iter, -k) && aff_add_term(hi, iter, -k)
                && aff_add_scaled(lo, lo, 1, k > 0 ? &hyp->lo : &hyp->hi, k)
                && aff_add_scaled(hi, hi, 1, k > 0 ? &hyp->hi : &hyp->lo, k);
        }
    }
    return true;
}

typedef struct {
    const RpFacts* facts;
    const RpEffects* guard;
    const AffAtom* iter;
    RpHyp* hyp;
} RpBounds;

static bool rp_expr_endpoints(Node* e, const RpBounds* bounds,
                              AffForm* lo, AffForm* hi) {
    AffForm raw, f;
    int budget = RP_EXPANSION_LIMIT;
    return aff_expr(e, &raw, true)
        && rp_expand(&f, &raw, bounds->facts, bounds->guard, bounds->iter, &budget)
        && rp_endpoints(&f, bounds->iter, bounds->hyp, lo, hi);
}

// Single-atom inequalities tighten the machine bounds used to establish
// that a modular expression also denotes its mathematical value.
static bool rp_fits_at(const AffForm* form, const RpBounds* bounds) {
    __int128 lo = form->c, hi = form->c;
    for (int i = 0; i < form->n; i++) {
        const AffAtom* at = &form->atoms[i];
        long min = at->kind == AFF_LEN ? 0 : LONG_MIN;
        long max = at->kind == AFF_LEN ? LONG_MAX - layout_array_header_bytes() : LONG_MAX;
        if (!rp_atom_untouched(at, bounds->guard)) {
            return false;
        }
        for (int j = 0; j < bounds->facts->n; j++) {
            const RpFact* fact = rp_fact_at(bounds->facts, j);
            const AffForm* f = &fact->form;
            if (fact->kind != RP_GE || f->n != 1 || !aff_atom_eq(at, &f->atoms[0])) {
                continue;
            }
            if (f->coeff[0] == 1 && -(__int128)f->c > min) {
                if (f->c == LONG_MIN) {
                    return false;
                }
                min = -f->c;
            } else if (f->coeff[0] == -1 && f->c < max) {
                max = f->c;
            }
        }
        if (min > max) {
            return false;
        }
        long k = form->coeff[i];
        lo += (__int128)k * (k > 0 ? min : max);
        hi += (__int128)k * (k > 0 ? max : min);
    }
    return lo >= LONG_MIN && hi <= LONG_MAX;
}

// 最終値だけでなく、評価される加減乗算の各部分式も int に収める。
static bool rp_safe_affine(Node* e, const RpBounds* bounds) {
    if (e->kind == ND_COPY) {
        return rp_safe_affine(e->left_child, bounds);
    }
    if (e->kind != ND_BINOP) {
        return true;
    }
    AffForm lo, hi;
    return rp_expr_endpoints(e, bounds, &lo, &hi)
        && rp_fits_at(&lo, bounds) && rp_fits_at(&hi, bounds)
        && rp_safe_affine(e->left_child, bounds)
        && rp_safe_affine(e->right_child, bounds);
}

// 同じ生成数を持つ配列の長さは、生成数が負でも等しい。
static bool rp_equal_lengths(AffForm* out, const AffForm* form, const RpBounds* bounds) {
    aff_const(out, form->c);
    for (int i = 0; i < form->n; i++) {
        AffAtom at = form->atoms[i];
        if (at.kind == AFF_LEN) {
            AffForm len = {.n = 1, .atoms = {at}, .coeff = {1}};
            const AffForm* count = rp_clamped_count(&len, bounds->facts, bounds->guard);
            for (int j = 0; count && j < bounds->facts->n; j++) {
                const RpFact* fact = rp_fact_at(bounds->facts, j);
                if (fact->kind != AFF_LEN || !fact->clamped) {
                    continue;
                }
                AffAtom equal = rp_len_atom(&fact->key);
                if (!rp_atom_untouched(&equal, bounds->guard)) {
                    continue;
                }
                AffForm lhs, rhs;
                int budget = RP_EXPANSION_LIMIT;
                if (aff_eq(count, &fact->form)
                        || (rp_expand(&lhs, count, bounds->facts, bounds->guard,
                                      bounds->iter, &budget)
                            && rp_expand(&rhs, &fact->form, bounds->facts, bounds->guard,
                                         bounds->iter, &budget) && aff_eq(&lhs, &rhs))) {
                    at = equal;
                    break;
                }
            }
        }
        if (!aff_add_term(out, &at, form->coeff[i])) {
            return false;
        }
    }
    return true;
}

typedef struct {
    int from, to;
    __int128 weight;
} RpConstraintEdge;

static int rp_constraint_vertex(AffAtom* atoms, int* count, const AffAtom* atom) {
    for (int i = 1; i < *count; i++) {
        if (aff_atom_eq(&atoms[i], atom)) {
            return i;
        }
    }
    atoms[*count] = *atom;
    return (*count)++;
}

static bool rp_difference_edge(const AffForm* form, AffAtom* atoms, int* vertices,
                               RpConstraintEdge* edge) {
    if (form->n == 0 || form->n > 2) {
        return false;
    }
    *edge = (RpConstraintEdge){.weight = form->c};
    for (int j = 0; j < form->n; j++) {
        if (form->coeff[j] == 1 && !edge->from) {
            edge->from = rp_constraint_vertex(atoms, vertices, &form->atoms[j]);
        } else if (form->coeff[j] == -1 && !edge->to) {
            edge->to = rp_constraint_vertex(atoms, vertices, &form->atoms[j]);
        } else {
            return false;
        }
    }
    return true;
}

#define RP_ASSUMPTION_LIMIT 64

// A path adds inequalities and cancels all intermediate variables. Try
// alternatives that greedy affine elimination may miss when another bound
// for the same variable is present.
static bool rp_prove_difference(const AffForm* diff, const AffForm* assumptions, int n) {
    if (n < 2) {
        return false;
    }
    AffAtom atoms[2 * (RP_ASSUMPTION_LIMIT + 1) + 1];
    int vertices = 1;
    RpConstraintEdge goal;
    if (!rp_difference_edge(diff, atoms, &vertices, &goal)) {
        return false;
    }
    RpConstraintEdge edges[RP_ASSUMPTION_LIMIT];
    int count = 0;
    for (int i = 0; i < n; i++) {
        if (rp_difference_edge(&assumptions[i], atoms, &vertices, &edges[count])) {
            count++;
        }
    }
    const __int128 infinity = (__int128)1 << 120;
    __int128 distance[sizeof(atoms) / sizeof(atoms[0])];
    for (int i = 0; i < vertices; i++) {
        distance[i] = infinity;
    }
    distance[goal.from] = 0;
    for (int round = 1; round < vertices; round++) {
        bool changed = false;
        for (int i = 0; i < count; i++) {
            RpConstraintEdge edge = edges[i];
            if (distance[edge.from] != infinity
                    && distance[edge.from] + edge.weight < distance[edge.to]) {
                distance[edge.to] = distance[edge.from] + edge.weight;
                changed = true;
            }
        }
        if (distance[goal.to] <= goal.weight) {
            return true;
        }
        if (!changed) {
            break;
        }
    }
    return false;
}

static bool rp_ge(const AffForm* a, const AffForm* b, const RpBounds* bounds) {
    AffForm diff;
    if (!aff_combine(&diff, a, b, -1)) {
        return false;
    }
    if (aff_prove_ge0(diff, &bounds->hyp->assump, 1)) {
        return true;
    }
    // Bound the search on large functions. Keep raw forms too, since an
    // opaque atom describes the runtime value without expanding equalities.
    AffForm assumptions[RP_ASSUMPTION_LIMIT];
    int n = 0;
    assumptions[n++] = bounds->hyp->assump;
    for (int i = bounds->facts->n - 1; i >= 0 && n + 2 <= RP_ASSUMPTION_LIMIT; i--) {
        const RpFact* fact = rp_fact_at(bounds->facts, i);
        AffForm raw = fact->form;
        int budget = RP_EXPANSION_LIMIT;
        if (fact->kind == RP_WRAP) {
            AffAtom at = rp_var_atom(&fact->key);
            AffForm expanded;
            if (!rp_atom_untouched(&at, bounds->guard)
                    || (bounds->iter && (aff_atom_eq(&at, bounds->iter)
                        || aff_mentions(&raw, bounds->iter)))
                    || !rp_expand(&expanded, &raw, bounds->facts, bounds->guard, NULL, &budget)
                    || !rp_fits_at(&expanded, bounds)) {
                continue;
            }
            AffForm var;
            aff_const(&var, 0);
            aff_add_term(&var, &at, 1);
            if (aff_combine(&raw, &var, &expanded, -1)) {
                assumptions[n++] = raw;
                if (aff_scale(&raw, -1)) {
                    assumptions[n++] = raw;
                }
            }
        } else if (fact->kind == AFF_LEN && fact->clamped) {
            // A generated length is at least its signed runtime count.
            AffAtom at = rp_len_atom(&fact->key);
            AffForm len = {0}, count;
            if (rp_atom_untouched(&at, bounds->guard)
                    && aff_add_term(&len, &at, 1)
                    && rp_expand(&count, &raw, bounds->facts, bounds->guard,
                                 bounds->iter, &budget)
                    && rp_fits_at(&count, bounds)
                    && aff_combine(&raw, &len, &count, -1)) {
                assumptions[n++] = raw;
            }
        } else if (fact->kind == RP_GE) {
            AffForm expanded;
            if (!rp_expand(&expanded, &raw, bounds->facts, bounds->guard, bounds->iter, &budget)) {
                continue;
            }
            assumptions[n++] = expanded;
            if (!aff_eq(&raw, &expanded)) {
                assumptions[n++] = raw;
            }
        }
    }
    for (int i = 1; i < n; i++) {
        // First try each inequality on its own, before greedy elimination.
        AffForm pair[] = {assumptions[i], assumptions[0]};
        if (aff_prove_ge0(diff, pair, 2)) {
            return true;
        }
    }
    if (aff_prove_ge0(diff, assumptions, n) || rp_prove_difference(&diff, assumptions, n)) {
        return true;
    }
    AffForm equal_diff;
    if (!rp_equal_lengths(&equal_diff, &diff, bounds)) {
        equal_diff = diff;
    }
    bool changed = !aff_eq(&diff, &equal_diff);
    for (int i = 0; i < n; i++) {
        AffForm equal;
        if (rp_equal_lengths(&equal, &assumptions[i], bounds)
                && !aff_eq(&equal, &assumptions[i])) {
            assumptions[i] = equal;
            changed = true;
        }
    }
    if (changed) {
        for (int i = 1; i < n; i++) {
            AffForm pair[] = {assumptions[i], assumptions[0]};
            if (aff_prove_ge0(equal_diff, pair, 2)) {
                return true;
            }
        }
    }
    return changed && (aff_prove_ge0(equal_diff, assumptions, n)
        || rp_prove_difference(&equal_diff, assumptions, n));
}

// Only instances whose uses are accounted for here can supply content bounds.
// A class value has reference semantics, so even a plain copy is an escape.
typedef enum { RP_ROWS, RP_DICT, RP_QUEUE, RP_TUPLES } RpCollectionKind;
typedef struct {
    Node* init;
    RpKey key;
    RpCollectionKind kind;
    AffForm length;
    bool nonnegative;
    unsigned components;
    bool valid;
    Node** writes;
    int nwrites;
    int seen;
} RpCollection;

#define RP_COLLECTION_LIMIT 16
static RpCollection rp_collections[RP_COLLECTION_LIMIT];
static int rp_collection_count;
static RpCollection* rp_certifying;

static bool rp_slot(const Node* e) {
    return e && (e->kind == ND_LVAR || e->kind == ND_GVAR);
}

static bool rp_slot_key(Node* e, const RpKey* key) {
    if (!rp_slot(e)) {
        return false;
    }
    RpKey slot = rp_key_of_node(e);
    return rp_key_eq(&slot, key);
}

static bool rp_collection_method(const RpCollection* c, Node* e, const char* name) {
    return e && (e->kind == ND_MCALL || e->kind == ND_MEMBER)
        && rp_slot_key(e->left_child, &c->key) && rp_named_method(e, name);
}

static bool rp_collection_bounds(const RpCollection* c, const RpBounds* bounds,
                                 AffForm* lo, AffForm* hi) {
    if (!rp_facts_has(bounds->facts, &(RpFact){
                .key = c->key, .kind = RP_COLLECTION, .form = c->length})) {
        return false;
    }
    int budget = RP_EXPANSION_LIMIT;
    if (!rp_expand(hi, &c->length, bounds->facts, bounds->guard, NULL, &budget)) {
        return false;
    }
    AffForm zero = {0};
    *lo = zero;
    if (c->kind != RP_DICT) {
        // The initial queue seed may be zero even for an empty graph.
        if (c->kind == RP_QUEUE && !rp_ge(hi, &(AffForm){.c = 1}, bounds)) {
            return false;
        }
        if (!c->nonnegative) {
            *lo = *hi;
            if (!aff_scale(lo, -1)) {
                return false;
            }
        }
        return aff_combine(hi, hi, &(AffForm){.c = 1}, -1);
    }
    return true;
}

static Node* rp_mod_divisor(Node* e) {
    return e && e->kind == ND_BINOP && e->op.binop == OP_MOD
        && e->type && e->type->kind == TY_INT ? e->right_child : NULL;
}

static bool rp_positive_divisor(const AffForm* divisor, const RpBounds* bounds,
                                AffForm* hi) {
    AffForm f, lo;
    int budget = RP_EXPANSION_LIMIT;
    return rp_expand(&f, divisor, bounds->facts, bounds->guard, bounds->iter, &budget)
        && rp_endpoints(&f, bounds->iter, bounds->hyp, &lo, hi)
        && rp_fits_int(&lo) && rp_fits_int(hi)
        && rp_ge(&lo, &(AffForm){.c = 1}, bounds);
}

// min の下限と max の上限は全引数が必要。逆側は1引数でよい。
// 印だけを返し、引数の評価木には触れない。
static int rp_remainder_fact(Node* e, const RpFacts* facts) {
    if (e->kind == ND_LVAR || e->kind == ND_GVAR) {
        RpKey key = rp_key_of_node(e);
        return rp_facts_find(facts, &key, RP_REMAINDER);
    }
    return -1;
}

static bool rp_element_form(const RpFact* fact, const RpKey* array,
                            const AffAtom* value, const RpEffects* guard, AffForm* out) {
    AffAtom length = rp_len_atom(array);
    if (fact->kind != RP_ELEMENT || !rp_key_eq(&fact->key, array)
            || !rp_atom_untouched(&length, guard)
            || guard->writes_unknown_elements
            || rp_touched(guard->elements, guard->nelements, array)
            || (guard->writes_places && rp_rw_key(array))) {
        return false;
    }
    aff_const(out, fact->form.c);
    for (int i = 0; i < fact->form.n; i++) {
        const AffAtom* atom = &fact->form.atoms[i];
        if (aff_atom_eq(atom, &rp_element_value)) {
            atom = value;
        } else if (!rp_atom_untouched(atom, guard) || aff_atom_eq(atom, value)) {
            return false;
        }
        if (!aff_add_term(out, atom, fact->form.coeff[i])) {
            return false;
        }
    }
    return true;
}

static Node* rp_element_base(Node* e) {
    Node* base = e && e->kind == ND_INDEX ? e->left_child : NULL;
    return base && base->type && base->type->kind == TY_ARRAY
        && (base->kind == ND_LVAR || base->kind == ND_GVAR) ? base : NULL;
}

static bool rp_element_enclosed(Node* base, const AffForm* limit, bool lower,
                                const RpBounds* bounds) {
    RpKey array = rp_key_of_node(base);
    RpFacts facts;
    rp_facts_copy(&facts, bounds->facts);
    for (int i = 0; i < bounds->facts->n; i++) {
        RpFact translated = {.kind = RP_GE};
        if (rp_element_form(rp_fact_at(bounds->facts, i), &array, &rp_element_value,
                            bounds->guard, &translated.form)) {
            rp_facts_add(&facts, &translated);
        }
    }
    AffForm value = {0};
    aff_add_term(&value, &rp_element_value, 1);
    RpBounds inner = *bounds;
    inner.facts = &facts;
    bool proved = facts.n > bounds->facts->n
        && (lower ? rp_ge(&value, limit, &inner) : rp_ge(limit, &value, &inner));
    rp_facts_dispose(&facts);
    return proved;
}

static bool rp_enclosed(Node* e, const AffForm* limit, bool lower,
                        const RpBounds* bounds, int depth) {
    if (depth == 0) {
        return false;
    }
    if (e->kind == ND_MINMAX && e->type->kind == TY_INT && !e->func) {
        bool all = (e->val != 0) == lower;
        for (Node* arg = e->args; arg; arg = arg->next) {
            if (rp_enclosed(arg, limit, lower, bounds, depth - 1) != all) {
                return !all;
            }
        }
        return all;
    }
    Node* lookup = e;
    long delta = 0;
    if (e->kind == ND_BINOP && e->op.binop == OP_SUB
            && const_int_value(e->right_child, &delta) && delta == 1) {
        lookup = e->left_child;
    } else {
        delta = 0;
    }
    for (int i = 0; i < rp_collection_count; i++) {
        RpCollection* c = &rp_collections[i];
        AffForm lo, hi;
        if (c->kind == RP_DICT && rp_collection_method(c, lookup, "__getitem__")
                && rp_collection_bounds(c, bounds, &lo, &hi)) {
            AffForm end = lower ? lo : hi;
            if (aff_combine(&end, &end, &(AffForm){.c = delta}, -1)
                    && (lower ? rp_ge(&end, limit, bounds) : rp_ge(limit, &end, bounds))) {
                return true;
            }
        }
    }
    Node* base = rp_element_base(e);
    if (base && rp_element_enclosed(base, limit, lower, bounds)) {
        return true;
    }
    Node* divisor = rp_mod_divisor(e);
    AffForm d, hi;
    bool remainder = divisor && aff_form_of_expr(divisor, &d)
        && rp_safe_affine(divisor, bounds);
    int fi = rp_remainder_fact(e, bounds->facts);
    if (fi >= 0) {
        RpKey key = rp_key_of_node(e);
        AffAtom at = rp_var_atom(&key);
        if ((!bounds->iter || !aff_atom_eq(&at, bounds->iter))
                && rp_atom_untouched(&at, bounds->guard)) {
            remainder = true;
            d = rp_fact_at(bounds->facts, fi)->form;
        }
    }
    if (remainder && rp_positive_divisor(&d, bounds, &hi)) {
        if (lower) {
            return rp_ge(&(AffForm){.c = 0}, limit, bounds);
        }
        return aff_combine(&hi, &hi, &(AffForm){.c = 1}, -1)
            && rp_ge(limit, &hi, bounds);
    }
    AffForm lo, raw, value;
    if (rp_safe_affine(e, bounds) && rp_expr_endpoints(e, bounds, &lo, &hi)
            && (lower ? rp_ge(&lo, limit, bounds) : rp_ge(limit, &hi, bounds))) {
        return true;
    }
    int budget = RP_EXPANSION_LIMIT;
    return aff_expr(e, &raw, true)
        && rp_value_form(&value, &raw)
        && rp_expand(&raw, &value, bounds->facts, bounds->guard, bounds->iter, &budget)
        && (lower ? rp_ge(&value, limit, bounds) : rp_ge(limit, &value, bounds));
}

static bool rp_index_interval(Node* index, const AffForm* len, const RpBounds* bounds,
                              bool* nonnegative) {
    AffForm max, min = *len;
    if (!aff_combine(&max, len, &(AffForm){.c = 1}, -1)
            || !rp_enclosed(index, &max, false, bounds, 16)) {
        return false;
    }
    if (rp_enclosed(index, &(AffForm){.c = 0}, true, bounds, 16)) {
        *nonnegative = true;
        return true;
    }
    *nonnegative = false;
    return index->kind != ND_MINMAX && aff_scale(&min, -1)
        && rp_enclosed(index, &min, true, bounds, 16);
}

static void rp_warn_outside(Node* access, const AffForm* len, const RpBounds* bounds) {
    Node* index = access->right_child;
    AffForm below = *len;
    if (!rp_enclosed(index, len, true, bounds, 16)
            && !(aff_scale(&below, -1)
                && aff_combine(&below, &below, &(AffForm){.c = 1}, -1)
                && rp_enclosed(index, &below, false, bounds, 16))) {
        return;
    }
    long start, end, value;
    if (!index_span(access, index, &start, &end)) {
        return;
    }
    bool have_val = const_int_value(index, &value);
    if (!have_val) {
        AffForm raw, exp;
        int budget = RP_EXPANSION_LIMIT;
        if (aff_form_of_expr(index, &raw)
                && rp_expand(&exp, &raw, bounds->facts, bounds->guard, NULL, &budget)
                && exp.n == 0) {
            value = exp.c;
            have_val = true;
        }
    }
    if (len->n == 0) {
        if (have_val) {
            error_at(start, end, "添え字%ldは長さ%ldの範囲外です", value, len->c);
        } else {
            error_at(start, end, "添え字は長さ%ldの範囲外です", len->c);
        }
    } else if (have_val) {
        error_at(start, end, "添え字%ldは常に対象の範囲外です", value);
    } else {
        error_at(start, end, "添え字は常に対象の範囲外です");
    }
}

// 添え字が、囲むどの範囲ループの変数にも依存しないか。依存しない添え字は
// 何周目でも同じ値になるので、ループの外と同じ手順で範囲外を診断できる。
// 本体で書き換わる値を含むときは、展開に失敗して false を返す。
static bool rp_index_loop_free(Node* index, const RpFacts* facts, const RpCtx* ctxs,
                               const RpEffects* guard) {
    AffForm raw, expanded;
    int budget = RP_EXPANSION_LIMIT;
    if (!aff_form_of_expr(index, &raw) || !rp_expand(&expanded, &raw, facts, guard, NULL, &budget)) {
        return false;
    }
    for (const RpCtx* ctx = ctxs; ctx; ctx = ctx->next) {
        for (int i = 0; i < raw.n; i++) {
            if (aff_atom_eq(&raw.atoms[i], &ctx->var)) {
                return false;
            }
        }
        for (int i = 0; i < expanded.n; i++) {
            if (aff_atom_eq(&expanded.atoms[i], &ctx->var)) {
                return false;
            }
        }
    }
    return true;
}

static void rp_prove_row_index(Node* node, const RpFacts* facts, const RpCtx* ctxs,
                               const RpEffects* guard) {
    Node* root = node->left_child->left_child;
    if (!rp_slot(root) || guard->writes_array_slots) {
        return;
    }
    RpKey key = rp_key_of_node(root);
    AffAtom length = rp_len_atom(&key);
    int fi = rp_facts_find(facts, &key, RP_ROW_COUNT);
    if (fi < 0 || !rp_atom_untouched(&length, guard)) {
        return;
    }
    RpHyp hyp = {0};
    RpBounds bounds = {facts, guard, NULL, &hyp};
    AffForm count;
    int budget = RP_EXPANSION_LIMIT;
    if (!rp_expand(&count, &rp_fact_at(facts, fi)->form, facts, guard, NULL, &budget)) {
        return;
    }
    bool nonnegative;
    // A nonnegative index below the signed count is below its clamped length.
    if (rp_index_interval(node->right_child, &count, &bounds, &nonnegative)
            && nonnegative) {
        node->idx_trusted = true;
        return;
    }
    // 長方形の行の長さ max(0, count) に対し、添え字が count 以上か -count 未満なら
    // どの行でも範囲外（空の行はどの添え字も範囲外）。1 次元の診断と同じく、
    // 長さが定数か、値域の宣言がある場合だけ報告する。
    bool have_ranges = false;
    for (int i = 0; i < facts->n; i++) {
        have_ranges |= (facts->v[i].sig & RP_SIG_GE) != 0;
    }
    if ((count.n == 0 ? count.c >= 0 : have_ranges)
            && error_diag_count == 0 && !rp_function->from_prelude
            && (!ctxs || rp_index_loop_free(node->right_child, facts, ctxs, guard))) {
        rp_warn_outside(node, &count, &bounds);
    }
}

static void rp_try_prove(Node* node, const RpFacts* facts, const RpCtx* ctxs,
                         const RpEffects* guard) {
    Node* base = node->left_child;
    if (rp_solving_loop || rp_certifying || node->idx_trusted || node->idx_normalize_only || guard->clear_all
            || !base || !base->type || base->type->kind != TY_ARRAY) {
        return;
    }
    if (base->kind == ND_INDEX) {
        rp_prove_row_index(node, facts, ctxs, guard);
        return;
    }
    if (!rp_slot(base)) {
        return;
    }
    Node* index = node->right_child;
    bool interval_index = rp_collection_count || index->kind == ND_MINMAX || rp_element_base(index) || rp_mod_divisor(index)
        || rp_remainder_fact(index, facts) >= 0;
    bool have_ranges = false;
    for (int i = 0; i < facts->n; i++) {
        have_ranges |= (facts->v[i].sig & RP_SIG_GE) != 0;
    }
    RpKey key = rp_key_of_node(base);
    if (!ctxs && !interval_index && !have_ranges && rp_facts_find(facts, &key, AFF_LEN) < 0) {
        return;
    }
    AffAtom la = rp_len_atom(&key);
    if (!rp_atom_untouched(&la, guard)) {
        return;
    }
    AffForm raw_len, len, raw_idx;
    aff_const(&raw_len, 0);
    aff_add_term(&raw_len, &la, 1);
    int budget = RP_EXPANSION_LIMIT;
    if (!rp_expand(&len, &raw_len, facts, guard, NULL, &budget)) {
        return;
    }
    bool affine = aff_form_of_expr(index, &raw_idx);
    RpHyp no_hyp = {0};
    RpBounds bounds = {facts, guard, NULL, &no_hyp};
    bool nonnegative;
    bool inside = (interval_index || have_ranges || len.n == 0)
        && (rp_index_interval(index, &len, &bounds, &nonnegative)
            || (!aff_eq(&len, &raw_len)
                && rp_index_interval(index, &raw_len, &bounds, &nonnegative)));
    if (inside && nonnegative) {
        node->idx_trusted = true;
        return;
    }
    if (!inside && (have_ranges || len.n == 0)
            && error_diag_count == 0 && !rp_function->from_prelude
            && (!ctxs || rp_index_loop_free(index, facts, ctxs, guard))) {
        rp_warn_outside(node, &len, &bounds);
        if (!aff_eq(&len, &raw_len)) {
            rp_warn_outside(node, &raw_len, &bounds);
        }
    }
    for (const RpCtx* ctx = ctxs; ctx; ctx = ctx->next) {
        if (!ctx->var_stable || !rp_atom_untouched(&ctx->var, guard)) {
            continue;
        }
        if (rp_try_wrapped_index(node, &key, ctx)) {
            return;
        }
        if (!rp_form_stable(&ctx->lo, ctx) || !rp_form_stable(&ctx->hi, ctx)) {
            continue;
        }
        bounds.iter = NULL;
        bounds.hyp = &no_hyp;
        RpCtx expanded = *ctx;
        AffForm idx, var, rest;
        budget = RP_EXPANSION_LIMIT;
        if (!rp_expand(&expanded.lo, &ctx->lo, facts, guard, &ctx->var, &budget)
                || !rp_expand(&expanded.hi, &ctx->hi, facts, guard, &ctx->var, &budget)
                || !rp_fits_at(&expanded.lo, &bounds) || !rp_fits_at(&expanded.hi, &bounds)) {
            continue;
        }
        RpHyp hyps[2];
        int nh = rp_hypotheses(&expanded, hyps);
        // The source endpoints were captured before the loop. Only use
        // bounds on them when their atoms are stable across iterations.
        bounds.iter = NULL;
        bounds.hyp = &no_hyp;
        AffForm direction;
        if (nh == 2 && aff_combine(&direction, &expanded.hi, &expanded.lo, -1)
                && rp_ge(&direction, &(AffForm){0}, &bounds)) {
            nh = 1;
        } else if (nh == 2 && !expanded.incl
                && rp_ge(&expanded.lo, &expanded.hi, &bounds)) {
            hyps[0] = hyps[1];
            nh = 1;
        }
        bool all_inside = nh > 0;
        bool all_nonnegative = true;
        for (int h = 0; h < nh && all_inside; h++) {
            bounds.iter = &ctx->var;
            bounds.hyp = &hyps[h];
            all_inside = rp_index_interval(index, &len, &bounds, &nonnegative);
            if (!all_inside) {
                // A completed access can establish the signed count as a lower bound on length.
                const AffForm* count = rp_clamped_count(&len, facts, guard);
                all_inside = count && rp_ge(&len, count, &bounds)
                    && rp_index_interval(index, count, &bounds, &nonnegative)
                    && nonnegative;
            }
            all_nonnegative &= all_inside && nonnegative;
        }
        if (all_inside) {
            node->idx_trusted = all_nonnegative;
            node->idx_normalize_only = !all_nonnegative;
            return;
        }
        if (!affine || !rp_expand(&idx, &raw_idx, facts, guard, &ctx->var, &budget)) {
            continue;
        }
        long vc = 0;
        for (int i = 0; i < idx.n; i++) {
            if (aff_atom_eq(&idx.atoms[i], &ctx->var)) {
                vc = idx.coeff[i];
            }
        }
        aff_const(&var, 0);
        if (vc != 1 || !aff_add_term(&var, &ctx->var, 1)
                || !aff_combine(&rest, &idx, &var, -1)) {
            continue;
        }

        bool all_trusted = nh > 0;
        bool all_disjoint = nh > 0;
        for (int h = 0; h < nh; h++) {
            AffForm ilo, ihi, claim;
            if (!aff_combine(&ilo, &hyps[h].lo, &rest, 1)
                    || !aff_combine(&ihi, &hyps[h].hi, &rest, 1)) {
                all_trusted = false;
                all_disjoint = false;
                break;
            }
            bool up = aff_combine(&claim, &len, &ihi, -1)
                && aff_combine(&claim, &claim, &(AffForm){.c = 1}, -1)
                && aff_prove_ge0(claim, &hyps[h].assump, 1);
            if (!up && ctx->counter) {
                up = rp_clamped_upper(&expanded.hi, &len, &rest, facts, guard);
            }
            bounds.iter = &ctx->var;
            bounds.hyp = &hyps[h];
            bool children_fit = index->kind != ND_BINOP
                || (rp_safe_affine(index->left_child, &bounds)
                    && rp_safe_affine(index->right_child, &bounds));
            all_trusted &= up && children_fit && aff_prove_ge0(ilo, &hyps[h].assump, 1);

            // 範囲外診断にも、空でないことと wrap しないことが必要。
            bool dis = false;
            if (rp_fits_int(&ilo) && rp_fits_int(&ihi)
                    && aff_prove_ge0(hyps[h].assump, NULL, 0)) {
                dis = aff_combine(&claim, &ilo, &len, -1)
                    && aff_prove_ge0(claim, &hyps[h].assump, 1);
                if (!dis && aff_add_scaled(&claim, &len, -1, &ihi, -1)
                        && aff_combine(&claim, &claim, &(AffForm){.c = 1}, -1)) {
                    dis = aff_prove_ge0(claim, &hyps[h].assump, 1);
                }
            }
            all_disjoint &= dis;
        }
        if (all_trusted) {
            node->idx_trusted = true;
            return;
        }
        if (all_disjoint && !error_capture_enabled()) {
            error_node(node->right_child,
                "添え字は常に対象の範囲外です（使えるのは-長さから長さ-1までです）");
            return;
        }
    }
    if (inside) {
        node->idx_normalize_only = true;
    }
}

static bool rp_same_slot(Node* a, Node* b) {
    if (!a || !b || a->kind != b->kind || (a->kind != ND_LVAR && a->kind != ND_GVAR)) {
        return false;
    }
    RpKey key = rp_key_of_node(a);
    RpKey other = rp_key_of_node(b);
    return rp_key_eq(&key, &other);
}

static bool rp_same_saved_index(Node* read, Node* saved) {
    return (read->kind == ND_ASSIGN && read->no_bind_copy
            && rp_same_slot(read->left_child, saved))
        || (read->kind == ND_NUM && saved->kind == ND_NUM && read->val == saved->val);
}

static void rp_repeat_check(Node* read, Node* repeated) {
    repeated->idx_trusted = read->idx_trusted;
    repeated->idx_normalize_only = !read->idx_trusted;
}

// 書き戻しは現在の場所を辿る。検査を共有できるのは、元と同じ
// 経路を退避済みの添え字で辿り、途中で配列が変わらない場合だけ。
static bool rp_repeat_place(Node* read, Node* store, const RpEffects* guard) {
    if (rp_same_slot(read, store)) {
        RpKey key = rp_key_of_node(read);
        AffAtom len = rp_len_atom(&key);
        return !rp_aliasable_slot(read) && !(key.global && guard->drops_globals)
            && rp_atom_untouched(&len, guard);
    }
    if (!read || !store || read->kind != ND_INDEX || store->kind != ND_INDEX
            || !read->left_child->type || read->left_child->type->kind != TY_ARRAY
            || !rp_same_saved_index(read->right_child, store->right_child)) {
        return false;
    }
    Node* base = read->left_child;
    if (base->kind == ND_ASSIGN && base->no_bind_copy) {
        base = base->right_child;
    }
    if (base->kind == ND_INDEX
            && (guard->drops_globals || guard->writes_places || guard->nlens)) {
        return false;
    }
    if (!rp_repeat_place(base, store->left_child, guard)) {
        return false;
    }
    rp_repeat_check(read, store);
    return true;
}

static void rp_mark_extreme(Node* block) {
    if (rp_solving_loop || rp_certifying || !block->extreme_store) {
        return;
    }
    Node* read = block->body->right_child;
    RpEffects guard = {0};
    rp_scan_expr(read, &guard);
    rp_scan_expr(block->body->next, &guard);
    rp_repeat_place(read, block->extreme_store, &guard);
}

// 複合更新の最初のアクセスは退避代入で包まれている。元の
// 基底・添え字で証明し、式を書き換えない判定だけを引き継ぐ。
static void rp_mark_opassign(Node* assign, const RpFacts* facts, const RpCtx* ctxs,
                             const RpEffects* guard) {
    Node* dest = assign->left_child;
    if (rp_solving_loop || rp_certifying || !assign->opassign_hoisted || !dest || dest->kind != ND_INDEX
            || dest->left_child->kind != ND_ASSIGN
            || dest->right_child->kind != ND_ASSIGN) {
        return;
    }
    Node access = *dest;
    access.left_child = dest->left_child->right_child;
    access.right_child = dest->right_child->right_child;
    rp_try_prove(&access, facts, ctxs, guard);
    dest->idx_trusted = access.idx_trusted;
    dest->idx_normalize_only = access.idx_normalize_only;
    // 右辺の最初の読み取りは、上の検査に使った退避スロットを読む。
    Node* rhs = assign->right_child;
    Node* read = rhs->left_child;
    if (rhs->kind == ND_BINOP && read && read->kind == ND_INDEX
            && dest->left_child->no_bind_copy
            && rp_same_slot(dest->left_child->left_child, read->left_child)
            && rp_same_saved_index(dest->right_child, read->right_child)) {
        rp_repeat_check(dest, read);
    }
    if (assign->reresolve) {
        rp_repeat_place(dest, assign->reresolve, guard);
    }
}

// ---- 添え字への印付けの歩行 ----
// 文の入口の事実に、評価順が確定する通過事実だけを足す。
// 同じ文の中で変更されうる値は guard で除外する。
static void rp_mark_expr(Node* e, const RpFacts* facts, RpCtx* ctxs,
                         const RpEffects* guard);
static bool rp_walk_stmt(Node* stmt, RpFacts* facts, RpCtx* ctxs);
static bool bounds_var(Node* e);
static bool bounds_index_parts(Node* e, Node** base, Node** index);
static Node* bounds_access(Node* stmt);
static void rp_condition(Node* e, const RpFacts* in, RpCtx* ctxs,
                         RpFacts* yes, RpFacts* no);

static void rp_flow_join(RpFacts* out, RpFacts* a, RpFacts* b) {
    rp_facts_meet(out, a, b);
    // One branch can have a symbolic generation count while the other
    // assigns both a fixed length and the corresponding count.
    if (!a->unreachable && !b->unreachable) {
        const RpFacts* paths[] = {a, b};
        RpEffects clean = {0};
        for (int edge = 0; edge < 2; edge++) {
            const RpFacts* from = paths[edge];
            const RpFacts* other = paths[1 - edge];
            for (int i = 0; i < from->n; i++) {
                const RpFact* fact = rp_fact_at(from, i);
                if (fact->kind != AFF_LEN || rp_facts_has(out, fact)) {
                    continue;
                }
                int j = rp_facts_find(other, &fact->key, AFF_LEN);
                if (j < 0 || rp_fact_at(other, j)->clamped || rp_fact_at(other, j)->form.n != 0) {
                    continue;
                }
                RpFact common = *fact;
                AffForm count;
                int budget = RP_EXPANSION_LIMIT;
                if (rp_expand(&common.form, &fact->form, from, &clean, NULL, &budget)
                        && !rp_form_mentions_key(&common.form, &common.key)
                        && rp_expand(&count, &common.form, other, &clean, NULL, &budget)
                        && count.n == 0 && (count.c < 0 ? 0 : count.c) == rp_fact_at(other, j)->form.c) {
                    RpHyp hyp = {0};
                    RpBounds bounds = {from, &clean, NULL, &hyp};
                    if (!fact->clamped
                            || (count.c >= 0 && rp_ge(&common.form, &(AffForm){0}, &bounds))) {
                        common.clamped = false;
                    }
                    if (!rp_facts_has(out, &common)) {
                        rp_facts_add(out, &common);
                    }
                }
            }
        }
    }
    rp_facts_dispose(a);
    rp_facts_dispose(b);
}

static void rp_record_accesses(Node* e, RpFacts* facts, const RpEffects* guard);

static void rp_record_update(Node* dest, RpFacts* facts, const RpEffects* guard) {
    if (dest->kind == ND_INDEX && dest->left_child->kind == ND_ASSIGN
            && dest->right_child->kind == ND_ASSIGN) {
        Node access = *dest;
        access.left_child = dest->left_child->right_child;
        access.right_child = dest->right_child->right_child;
        rp_record_accesses(&access, facts, guard);
    }
}

static void rp_mark_assignment(Node* stmt, const RpFacts* facts, RpCtx* ctxs,
                               const RpEffects* guard) {
    Node* rhs = stmt->right_child;
    Node* target = stmt->left_child;
    rp_mark_opassign(stmt, facts, ctxs, guard);
    if (stmt->opassign_hoisted) {
        RpFacts later;
        rp_facts_copy(&later, facts);
        rp_record_update(target, &later, guard);
        rp_mark_expr(rhs, &later, ctxs, guard);
        rp_facts_dispose(&later);
        rp_mark_expr(target, facts, ctxs, guard);
        return;
    }
    rp_mark_expr(rhs, facts, ctxs, guard);
    if (!target || target->kind == ND_LVAR || target->kind == ND_GVAR) {
        return;
    }
    RpFacts later;
    rp_facts_copy(&later, facts);
    rp_record_accesses(rhs, &later, guard);
    rp_mark_expr(target, &later, ctxs, guard);
    rp_facts_dispose(&later);
}

static void rp_mark_args(Node* a, const RpFacts* facts, RpCtx* ctxs,
                         const RpEffects* guard) {
    for (; a; a = a->next) {
        rp_mark_expr(a, facts, ctxs, guard);
    }
}

static void rp_mark_stmt_parts(Node* s, const RpFacts* facts,
                               RpCtx* ctxs, const RpEffects* guard) {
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
        rp_mark_assignment(s, facts, ctxs, guard);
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

static Node* rp_first_eager_read(Node* e) {
    if (!e) {
        return NULL;
    }
    switch (e->kind) {
    case ND_INDEX:
        return e;
    case ND_BINOP: {
        Node* left = rp_first_eager_read(e->left_child);
        return left || e->op.binop == OP_AND || e->op.binop == OP_OR
            ? left : rp_first_eager_read(e->right_child);
    }
    case ND_COPY:
    case ND_WIDEN:
        return rp_first_eager_read(e->left_child);
    case ND_MINMAX:
        for (Node* arg = e->args; arg; arg = arg->next) {
            Node* read = rp_first_eager_read(arg);
            if (read) {
                return read;
            }
        }
        return NULL;
    default:
        return NULL;
    }
}

static void rp_record_first_read(Node* evaluated, RpFacts* facts, const RpCtx* ctxs,
                                 const RpEffects* guard);

static void rp_mark_expr(Node* e, const RpFacts* facts, RpCtx* ctxs,
                         const RpEffects* guard) {
    if (rp_solving_loop || rp_certifying || facts->unreachable || !e || e->kind == ND_LAMBDA) {
        return;
    }
    if (e->kind == ND_CONDITIONAL || (e->kind == ND_BINOP
            && (e->op.binop == OP_AND || e->op.binop == OP_OR))) {
        RpFacts start, yes, no;
        rp_facts_copy(&start, facts);
        rp_apply_effects(&start, guard);
        rp_condition(e->kind == ND_CONDITIONAL ? e->cond : e, &start,
                     ctxs, &yes, &no);
        if (e->kind == ND_CONDITIONAL) {
            rp_walk_stmt(e->then, &yes, ctxs);
            rp_walk_stmt(e->els, &no, ctxs);
        }
        rp_facts_dispose(&start);
        rp_facts_dispose(&yes);
        rp_facts_dispose(&no);
        return;
    }
    switch (e->kind) {
    case ND_IF:
    case ND_WHILE:
    case ND_FOR:
        // 文の境界は越えない（本体側は文の歩行が扱う）
        return;
    case ND_BLOCK:
        if (e->proof_comp_expr) {
            RpFacts local;
            rp_facts_copy(&local, facts);
            rp_apply_effects(&local, guard);
            rp_walk_stmt(e, &local, ctxs);
            rp_facts_dispose(&local);
            return;
        }
        for (Node* t = e->body; t; t = t->next) {
            rp_mark_stmt_parts(t, facts, ctxs, guard);
        }
        for (Node* t = e->drop_frees; t; t = t->next) {
            rp_mark_stmt_parts(t, facts, ctxs, guard);
        }
        rp_mark_extreme(e);
        return;
    case ND_BINOP: {
        // 両辺を評価する演算。短絡は上の分岐で処理済み。
        RpFacts later;
        rp_facts_copy(&later, facts);
        rp_mark_expr(e->left_child, facts, ctxs, guard);
        rp_record_accesses(e->left_child, &later, guard);
        rp_record_first_read(e->left_child, &later, ctxs, guard);
        rp_mark_expr(e->right_child, &later, ctxs, guard);
        rp_facts_dispose(&later);
        return;
    }
    case ND_MINMAX: {
        RpFacts later;
        rp_facts_copy(&later, facts);
        for (Node* arg = e->args; arg; arg = arg->next) {
            rp_mark_expr(arg, &later, ctxs, guard);
            rp_record_accesses(arg, &later, guard);
            rp_record_first_read(arg, &later, ctxs, guard);
        }
        rp_facts_dispose(&later);
        return;
    }
    case ND_INDEX:
        if (e->right_child->kind == ND_ASSIGN
                && e->right_child->no_bind_copy
                && e->right_child->left_child->kind == ND_LVAR
                && !rp_aliasable_slot(e->right_child->left_child)) {
            // Some reads save the evaluated index for a later write. Use
            // its value for this read while leaving the save in the AST.
            Node access = *e;
            access.right_child = e->right_child->right_child;
            rp_try_prove(&access, facts, ctxs, guard);
            if (access.right_child == e->right_child->right_child) {
                e->idx_trusted = access.idx_trusted;
                e->idx_normalize_only = access.idx_normalize_only;
            }
        } else {
            rp_try_prove(e, facts, ctxs, guard);
        }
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

// prelude の正常 return を確認した長さ契約。read_ints は通常版の
// 早期 return と末尾、debug 版の末尾とも [0; n] を返す。
// read_tokens の早期 return [] は n == 0 のときだけ。
// read_ints2 の外側の長さは行ごとの入力実装に依存しない。
static bool rp_reader_count(Node* call, AffForm* out) {
    Function* fn = call->func;
    if (!fn || !fn->from_prelude || fn->klass || !call->args) {
        return false;
    }
    if ((fn->len == 9 && !memcmp(fn->name, "read_ints", 9))
            || (fn->len == 10 && !memcmp(fn->name, "read_ints2", 10))
            || (fn->len == 11 && !memcmp(fn->name, "read_tokens", 11))) {
        return aff_form_of_expr(call->args, out);
    }
    // read_ints_dec は最初に解決された read_ints の結果を受け取り、
    // 要素だけを書き換えて同じ配列を返す。
    if (fn->len == 13 && !memcmp(fn->name, "read_ints_dec", 13)
            && fn_body_checked(fn) && fn->body && fn->body->kind == ND_ASSIGN) {
        Node* rhs = fn->body->right_child;
        while (rhs && rhs->kind == ND_COPY) {
            rhs = rhs->left_child;
        }
        if (rhs && rhs->kind == ND_FUNCALL && rhs->func && rhs->func->from_prelude
                && rhs->func->len == 9 && !memcmp(rhs->func->name, "read_ints", 9)) {
            return aff_form_of_expr(call->args, out);
        }
    }
    return false;
}

// ---- 代入・append の事実の転送 ----
// 配列式の長さの形式。束縛コピーは透過し、リテラル・[fill; n]・
// 変数（事実か長さの原子）・繰り返し（__mul__）・連結（__add__）
// を扱う
static Node* rp_unwrap_copy(Node* e) {
    while (e && e->kind == ND_COPY) {
        e = e->left_child;
    }
    return e;
}

static bool rp_len_form_of_rhs(Node* rhs, AffForm* out, bool* clamped) {
    rhs = rp_unwrap_copy(rhs);
    if (!rhs) {
        return false;
    }
    switch (rhs->kind) {
    case ND_BLOCK:
        if (rhs->comp_block && rhs->proof_comp_unfiltered) {
            *out = rhs->rl_hi;
            *clamped = true;
            return true;
        }
        return false;
    case ND_ARRAY:
        aff_const(out, rhs->array_len);
        return true;
    case ND_NEWARRAY:
        *clamped = true;
        return aff_form_of_expr(rhs->right_child, out);
    case ND_LVAR:
    case ND_GVAR: {
        RpKey key = rp_key_of_node(rhs);
        AffAtom la = rp_len_atom(&key);
        aff_const(out, 0);
        return aff_add_term(out, &la, 1);
    }
    case ND_FUNCALL:
        *clamped = true;
        return rp_reader_count(rhs, out);
    case ND_MEMBER:
        if (rp_named_method(rhs, "cumsum") && rhs->left_child
                && rhs->left_child->type && rhs->left_child->type->kind == TY_ARRAY
                && rhs->left_child->type->elem->kind == TY_INT
                && rp_slot(rhs->left_child)) {
            return rp_len_form_of_rhs(rhs->left_child, out, clamped);
        }
        return false;
    case ND_MCALL: {
        // prelude の要素1個の配列の反復は [value; n] と同じ長さ。
        AffForm recv;
        bool recv_clamped = false;
        if (rhs->func && rhs->func->from_prelude
                && rhs->func->len == 7 && !memcmp(rhs->func->name, "__mul__", 7)
                && rhs->left_child && rhs->left_child->type
                && rhs->left_child->type->kind == TY_ARRAY
                && rhs->args && !rhs->args->next
                && rp_len_form_of_rhs(rhs->left_child, &recv, &recv_clamped)
                && !recv_clamped && recv.n == 0 && recv.c == 1) {
            *clamped = true;
            return aff_form_of_expr(rhs->args, out);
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
        if (fi < 0 || rp_fact_at(facts, fi)->clamped) {
            return false;
        }
        AffForm sub = rp_fact_at(facts, fi)->form;
        if (!aff_scale(&sub, f->coeff[i])
                || !aff_combine(&out, &out, &sub, 1)) {
            return false;
        }
    }
    *f = out;
    return true;
}

static void rp_transfer_append(Node* append, RpFacts* facts) {
    RpEffects eff = {0};
    rp_scan_expr(append->left_child, &eff);
    rp_scan_args(append->args, &eff);
    rp_apply_effects(facts, &eff);
    Node* target = append->left_child;
    if (rp_aliasable_slot(target) || (target->kind != ND_LVAR && target->kind != ND_GVAR)) {
        rp_scan_expr(append, &eff);
        rp_apply_effects(facts, &eff);
        return;
    }
    RpKey key = rp_key_of_node(target);
    int fi = rp_facts_find(facts, &key, 1);
    RpFact old = fi >= 0 ? *rp_fact_at(facts, fi) : (RpFact){.clamped = true};
    rp_facts_drop_len(facts, &key);
    if (!old.clamped && old.form.c < AFF_COEFF_MAX) {
        old.form.c++;
        rp_facts_set(facts, &key, 1, &old.form, false);
    }
}

// A nonnegative prefix endpoint is capped by the source length. Keep
// the exact length only when the source is known to reach that endpoint.
static bool rp_graph_row(const RpCollection* c, Node* e) {
    return e && e->kind == ND_INDEX && rp_slot_key(e->left_child, &c->key);
}

static bool rp_row_iteration(Node* assign) {
    if (assign->kind != ND_ASSIGN || !assign->left_child
            || assign->left_child->kind != ND_LVAR) {
        return false;
    }
    RpKey capture = rp_key_of_node(assign->left_child);
    if (rp_keyset_has(&rp_escaped, &capture)) {
        return false;
    }
    for (Node* n = assign->next; n; n = n->next) {
        if (n->kind == ND_WHILE && n->complexity_array_loop
                && n->complexity_iter_off == capture.off) {
            RpEffects effects = {0};
            rp_scan_expr(n, &effects);
            AffAtom length = rp_len_atom(&capture);
            return rp_atom_untouched(&length, &effects) && !effects.writes_unknown_elements
                && !rp_touched(effects.elements, effects.nelements, &capture);
        }
        if (n->kind != ND_ASSIGN || !n->left_child || n->left_child->kind != ND_LVAR) {
            break;
        }
    }
    return false;
}

static void rp_collection_write(RpCollection* c, Node* write) {
    for (int i = 0; i < c->nwrites; i++) {
        if (c->writes[i] == write) {
            return;
        }
    }
    c->writes = realloc(c->writes, sizeof(Node*) * (c->nwrites + 1));
    c->writes[c->nwrites++] = write;
}

static bool rp_collection_uses(RpCollection* c, Node* chain, Node* parent,
                               Node* grandparent, bool statements) {
    for (Node* e = chain; e; e = e->next) {
        if (e->kind == ND_BLOCK) {
            // Lowered loops retain their original operands as metadata.
            if (statements) {
                if (!rp_collection_uses(c, e->body, e, parent, true)) {
                    return false;
                }
            } else {
                for (Node* part = e->body; part; part = part->next) {
                    if (!rp_collection_uses(c, part, e, parent, false)) {
                        return false;
                    }
                }
            }
            if (!rp_collection_uses(c, e->drop_frees, e, parent, true)) {
                return false;
            }
            if (!statements) {
                break;
            }
            continue;
        }
        if (rp_slot_key(e, &c->key) && (!parent || parent != c->init
                || parent->left_child != e)) {
            if (!parent || parent->left_child != e) {
                if (c->kind == RP_TUPLES && parent && parent->kind == ND_ASSIGN
                        && parent->right_child == e && rp_row_iteration(parent)) {
                    if (!statements) {
                        break;
                    }
                    continue;
                }
                return false;
            }
            if (c->kind == RP_ROWS) {
                if (parent->kind == ND_LEN) {
                    continue;
                }
                if (parent->kind != ND_INDEX || !grandparent) {
                    return false;
                }
                if (grandparent->kind == ND_APPEND && grandparent->left_child == parent) {
                    rp_collection_write(c, grandparent);
                } else if (grandparent->right_child != parent || !rp_row_iteration(grandparent)) {
                    return false;
                }
            } else if (c->kind == RP_TUPLES) {
                if (parent->kind == ND_APPEND) {
                    rp_collection_write(c, parent);
                } else if (parent->kind == ND_INDEX) {
                    if (!grandparent || (grandparent->kind != ND_TINDEX
                            && (grandparent->kind != ND_ASSIGN
                                || grandparent->right_child != parent
                                || grandparent->left_child == parent))) {
                        return false;
                    }
                } else if (parent->kind != ND_LEN
                        && !rp_plain_array_sort(parent)) {
                    return false;
                }
            } else if (c->kind == RP_DICT) {
                if (rp_collection_method(c, parent, "__setitem__")) {
                    rp_collection_write(c, parent);
                } else if (!rp_collection_method(c, parent, "__getitem__")) {
                    return false;
                }
            } else if (!rp_collection_method(c, parent, "__bool__")
                    && !rp_collection_method(c, parent, "__pop_front__")
                    && !rp_collection_method(c, parent, "pop_front")
                    && !rp_collection_method(c, parent, "__push_back__")
                    && !rp_collection_method(c, parent, "push_back")) {
                return false;
            }
        }
        if (c->kind == RP_QUEUE && (rp_collection_method(c, e, "__pop_front__")
                || rp_collection_method(c, e, "pop_front"))) {
            if (!parent || parent->kind != ND_ASSIGN || parent->right_child != e) {
                return false;
            }
            rp_collection_write(c, parent);
        }
        if (c->kind == RP_QUEUE && (rp_collection_method(c, e, "__push_back__")
                || rp_collection_method(c, e, "push_back"))) {
            if (!statements) {
                return false; // the dunder returns a reference to its receiver
            }
            rp_collection_write(c, e);
        }
        if (!rp_collection_uses(c, e->left_child, e, parent, false)
                || !rp_collection_uses(c, e->right_child, e, parent, false)
                || !rp_collection_uses(c, e->cond, e, parent, false)
                || !rp_collection_uses(c, e->then, e, parent, statements && e->kind != ND_CONDITIONAL)
                || !rp_collection_uses(c, e->els, e, parent, statements && e->kind != ND_CONDITIONAL)
                || !rp_collection_uses(c, e->init, e, parent, false)
                || !rp_collection_uses(c, e->inc, e, parent, false)
                || !rp_collection_uses(c, e->reresolve, e, parent, false)) {
            return false;
        }
        Node* arguments[] = {e->args, e->named_args};
        for (int i = 0; i < 2; i++) {
            for (Node* arg = arguments[i]; arg; arg = arg->next) {
                if (!rp_collection_uses(c, arg, e, parent, false)) {
                    return false;
                }
            }
        }
        if (!rp_collection_uses(c, e->drop_frees, e, parent, true)) {
            return false;
        }
        if (!statements) {
            break;
        }
    }
    return true;
}

static bool rp_stored_value_in_range(Node* value, const AffForm* lo, const AffForm* hi,
                                     RpBounds bounds, const RpCtx* ctxs) {
    if (rp_enclosed(value, lo, true, &bounds, 16)
            && rp_enclosed(value, hi, false, &bounds, 16)) {
        return true;
    }
    for (const RpCtx* ctx = ctxs; ctx; ctx = ctx->next) {
        if (!ctx->var_stable || !rp_atom_untouched(&ctx->var, bounds.guard)
                || !rp_form_stable(&ctx->lo, ctx) || !rp_form_stable(&ctx->hi, ctx)) {
            continue;
        }
        RpCtx expanded = *ctx;
        int budget = RP_EXPANSION_LIMIT;
        if (!rp_expand(&expanded.lo, &ctx->lo, bounds.facts, bounds.guard, &ctx->var, &budget)
                || !rp_expand(&expanded.hi, &ctx->hi, bounds.facts, bounds.guard, &ctx->var, &budget)
                || !rp_fits_int(&expanded.lo) || !rp_fits_int(&expanded.hi)) {
            continue;
        }
        RpHyp hyps[2];
        int count = rp_hypotheses(&expanded, hyps);
        bool proved = count > 0;
        for (int h = 0; h < count && proved; h++) {
            bounds.iter = &ctx->var;
            bounds.hyp = &hyps[h];
            proved = rp_enclosed(value, lo, true, &bounds, 16)
                && rp_enclosed(value, hi, false, &bounds, 16);
        }
        if (proved) {
            return true;
        }
    }
    return false;
}

static void rp_validate_write(Node* stmt, const RpFacts* facts, const RpCtx* ctxs) {
    RpCollection* c = rp_certifying;
    if (!c || rp_solving_loop || !c->valid) {
        return;
    }
    int w = 0;
    for (; w < c->nwrites; w++) {
        if (c->writes[w] == stmt) {
            break;
        }
    }
    if (w == c->nwrites) {
        return;
    }
    if (w >= c->seen) {
        c->writes[w] = c->writes[c->seen];
        c->writes[c->seen++] = stmt;
    }
    if (c->kind == RP_QUEUE && stmt->kind == ND_ASSIGN) {
        c->valid = rp_facts_find(facts, &c->key, RP_NONEMPTY) >= 0;
        return;
    }
    Node* value = stmt->args;
    if (c->kind == RP_DICT && value) {
        value = value->next;
    }
    if (!value || !value->type || (c->kind != RP_TUPLES && value->type->kind != TY_INT)) {
        c->valid = false;
        return;
    }
    long seed;
    if (c->kind == RP_QUEUE && const_int_value(value, &seed) && seed == 0) {
        return;
    }
    if (c->kind == RP_ROWS && !c->nonnegative && stmt->next
            && stmt->next->kind == ND_APPEND && rp_graph_row(c, stmt->next->left_child)
            && rp_same_slot(stmt->next->left_child->right_child, value)
            && rp_same_slot(stmt->next->args, stmt->left_child->right_child)) {
        // Adjacent reciprocal appends of plain integers have no observation
        // between them. The second access checks the first stored endpoint.
        if (!rp_aliasable_slot(value) && !rp_aliasable_slot(stmt->next->args)) {
            return;
        }
    }
    RpEffects effects = {0};
    rp_scan_expr(stmt, &effects);
    RpHyp hyp = {0};
    RpBounds bounds = {facts, &effects, NULL, &hyp};
    AffForm lo = {0}, hi;
    int budget = RP_EXPANSION_LIMIT;
    c->valid = rp_expand(&hi, &c->length, facts, &effects, NULL, &budget);
    if (c->valid && c->kind != RP_DICT) {
        if (!c->nonnegative) {
            lo = hi;
            c->valid = aff_scale(&lo, -1);
        }
        c->valid &= aff_combine(&hi, &hi, &(AffForm){.c = 1}, -1);
    }
    if (c->kind == RP_TUPLES) {
        value = rp_unwrap_copy(value);
        if (!c->valid || value->kind != ND_TUPLE || !rp_integer_tuple(value->type)) {
            c->valid = false;
            return;
        }
        unsigned bit = 1;
        for (Node* part = value->args; part && bit; part = part->next, bit <<= 1) {
            if ((c->components & bit) && (part->type->kind != TY_INT
                    || !rp_stored_value_in_range(part, &lo, &hi, bounds, ctxs))) {
                c->components &= ~bit;
            }
        }
        c->components &= bit - 1;
        c->valid = c->components != 0;
        return;
    }
    long one;
    if (c->kind == RP_DICT && value->kind == ND_BINOP && value->op.binop == OP_ADD
            && const_int_value(value->right_child, &one) && one == 1) {
        // The ordinal is below a physical array length. Adding one
        // therefore fits in a machine integer, including at the last key.
        c->valid = c->valid && aff_combine(&hi, &hi, &(AffForm){.c = 1}, -1)
            && rp_enclosed(value->left_child, &lo, true, &bounds, 16)
            && rp_enclosed(value->left_child, &hi, false, &bounds, 16);
        return;
    }
    c->valid = c->valid && rp_stored_value_in_range(value, &lo, &hi, bounds, ctxs);
}

static void rp_activate_collection(Node* stmt, RpFacts* facts) {
    for (int i = 0; i < rp_collection_count; i++) {
        RpCollection* c = &rp_collections[i];
        if (c->init == stmt && c->valid && (c->kind != RP_TUPLES || c != rp_certifying)) {
            rp_facts_add(facts, &(RpFact){
                .key = c->key, .kind = RP_COLLECTION, .form = c->length,
                .components = c->components});
        }
    }
}

static void rp_store_collection_value(Node* stmt, const RpFacts* before,
                                      RpFacts* after, const RpEffects* effects) {
    if (!rp_slot(stmt->left_child) || rp_aliasable_slot(stmt->left_child)) {
        return;
    }
    Node* rhs = rp_unwrap_copy(stmt->right_child);
    RpKey target = rp_key_of_node(stmt->left_child);
    RpHyp hyp = {0};
    RpBounds bounds = {before, effects, NULL, &hyp};
    for (int i = 0; i < rp_collection_count; i++) {
        RpCollection* c = &rp_collections[i];
        bool row = c->kind == RP_ROWS && rp_graph_row(c, rhs) && rp_row_iteration(stmt);
        bool pop = c->kind == RP_QUEUE && (rp_collection_method(c, rhs, "__pop_front__")
                || rp_collection_method(c, rhs, "pop_front"))
            && rp_facts_find(before, &c->key, RP_NONEMPTY) >= 0;
        AffForm lo, hi;
        if ((!row && !pop) || !rp_collection_bounds(c, &bounds, &lo, &hi)
                || rp_form_mentions_key(&lo, &target) || rp_form_mentions_key(&hi, &target)
                || rp_key_eq(&c->key, &target)) {
            continue;
        }
        AffForm value = {0};
        AffAtom atom = row ? rp_element_value : rp_var_atom(&target);
        aff_add_term(&value, &atom, 1);
        if (row) {
            RpFact lower = {.kind = RP_ELEMENT, .key = target}, upper = lower;
            if (aff_combine(&lower.form, &value, &lo, -1)
                    && aff_combine(&upper.form, &hi, &value, -1)) {
                rp_facts_add(after, &lower);
                rp_facts_add(after, &upper);
            }
        } else {
            rp_assume_ge(after, &value, &lo, false);
            rp_assume_ge(after, &hi, &value, false);
        }
    }
}

// Read an immutable tuple, carry its component mask through the temporary
// used by destructuring, then turn each selected component into scalar bounds.
static void rp_store_tuple_value(Node* stmt, const RpFacts* before,
                                 RpFacts* after, const RpEffects* effects) {
    Node* dest = stmt->left_child;
    Node* rhs = rp_unwrap_copy(stmt->right_child);
    if (!dest || dest->kind != ND_LVAR || !rhs || !rhs->type) {
        return;
    }
    RpKey target = rp_key_of_node(dest);
    if (!rp_safe_read_slot(dest) || rp_keyset_has(&rp_escaped, &target)) {
        return;
    }
    while (rhs->kind == ND_TCOPY) {
        rhs = rhs->left_child;
    }
    Node* base = rhs;
    if (rhs->kind == ND_INDEX || rhs->kind == ND_TINDEX) {
        base = rhs->left_child;
    }
    if (!rp_slot(base) || !rp_safe_read_slot(base)) {
        return;
    }
    RpKey source = rp_key_of_node(base);
    AffAtom slot = base->type && base->type->kind == TY_ARRAY
        ? rp_len_atom(&source) : rp_var_atom(&source);
    if (!rp_atom_untouched(&slot, effects) || rp_keyset_has(&rp_escaped, &source)) {
        return;
    }
    for (int i = 0; i < before->n; i++) {
        RpFact fact = *rp_fact_at(before, i);
        if (!rp_key_eq(&source, &fact.key)
                || rp_form_mentions_key(&fact.form, &target)
                || (fact.kind != RP_COLLECTION && fact.kind != RP_TUPLE_CAPTURE
                    && fact.kind != RP_TUPLE_VALUE)) {
            continue;
        }
        // Tuple certificates use a literal bound or a single count slot.
        if (!fact.components || (fact.form.n && !rp_atom_untouched(&fact.form.atoms[0], effects))) {
            continue;
        }
        if (rhs->kind == ND_TINDEX) {
            if (fact.kind != RP_TUPLE_VALUE || rhs->val < 0
                    || rhs->val >= (long)(sizeof(unsigned) * CHAR_BIT)
                    || !(fact.components & (1u << rhs->val))) {
                continue;
            }
            AffForm value = {.n = 1, .atoms = {rp_var_atom(&target)}, .coeff = {1}};
            rp_assume_ge(after, &value, &(AffForm){0}, false);
            rp_assume_ge(after, &fact.form, &value, true);
        } else if ((rhs->kind == ND_INDEX && fact.kind != RP_TUPLE_VALUE)
                || (rp_slot(rhs) && fact.kind == RP_TUPLE_VALUE)) {
            fact.key = target;
            fact.kind = RP_TUPLE_VALUE;
            rp_facts_add(after, &fact);
        } else if (rp_slot(rhs) && fact.kind == RP_COLLECTION && rp_row_iteration(stmt)) {
            fact.key = target;
            fact.kind = RP_TUPLE_CAPTURE;
            rp_facts_add(after, &fact);
        }
    }
}

static bool rp_prefix_slice_length(Node* slice, const RpFacts* facts,
                                   const RpEffects* guard, AffForm* out) {
    if (slice->slice_prefix <= 0) {
        return false;
    }
    Node* base = slice->left_child->right_child;
    if (base->kind != ND_LVAR && base->kind != ND_GVAR) {
        return false;
    }
    RpKey src = rp_key_of_node(base);
    AffAtom length = rp_len_atom(&src);
    AffForm raw = {0}, len, cap = {.c = slice->slice_prefix};
    RpHyp hyp = {0};
    RpBounds bounds = {facts, guard, NULL, &hyp};
    int budget = RP_EXPANSION_LIMIT;
    if (!aff_add_term(&raw, &length, 1)
            || !rp_expand(&len, &raw, facts, guard, NULL, &budget)
            || !(rp_ge(&len, &cap, &bounds) || rp_ge(&raw, &cap, &bounds))) {
        return false;
    }
    *out = cap;
    return true;
}

// A strict upper comparison against an int suffices for incrementing by one.
static bool rp_below_int_max(const AffAtom* value, const RpBounds* bounds) {
    for (int i = 0; i < bounds->facts->n; i++) {
        const RpFact* fact = rp_fact_at(bounds->facts, i);
        const AffForm* form = &fact->form;
        if (fact->kind != RP_GE || form->c >= 0 || form->n > 2) {
            continue;
        }
        bool bounded = false;
        for (int j = 0; j < form->n; j++) {
            if (aff_atom_eq(value, &form->atoms[j])) {
                bounded = form->coeff[j] == -1;
            } else if (form->coeff[j] != 1 || !rp_atom_untouched(&form->atoms[j], bounds->guard)) {
                bounded = false;
                break;
            }
        }
        if (bounded && rp_atom_untouched(value, bounds->guard)) {
            return true;
        }
    }
    return false;
}

static bool rp_nonnegative_assignment(Node* rhs, const RpBounds* bounds) {
    long constant;
    if (const_int_value(rhs, &constant)) {
        return constant >= 0;
    }
    if (rhs->kind != ND_BINOP || rhs->op.binop != OP_ADD) {
        return false;
    }
    long step;
    AffForm before;
    return const_int_value(rhs->right_child, &step) && step == 1
        && aff_form_of_expr(rhs->left_child, &before) && before.n == 1
        && before.c == 0 && before.coeff[0] == 1
        && rp_enclosed(rhs->left_child, &(AffForm){0}, true, bounds, 16)
        && rp_below_int_max(&before.atoms[0], bounds);
}

static void rp_transfer_decrement(const RpKey* key, Node* rhs, const RpFacts* facts,
                                  const RpEffects* guard, RpFacts* translated) {
    long one;
    if (rhs->kind != ND_BINOP || rhs->op.binop != OP_SUB
            || !const_int_value(rhs->right_child, &one) || one != 1
            || !rp_slot(rhs->left_child)) {
        return;
    }
    RpKey source = rp_key_of_node(rhs->left_child);
    AffAtom value = rp_var_atom(key);
    AffForm result = {.c = -1, .n = 1, .atoms = {value}, .coeff = {1}};
    RpHyp hyp = {0};
    RpBounds bounds = {facts, guard, NULL, &hyp};
    if (!rp_key_eq(key, &source) || !rp_fits_at(&result, &bounds)) {
        return;
    }
    for (int i = 0; i < facts->n; i++) {
        RpFact fact = *rp_fact_at(facts, i);
        if (fact.kind != RP_GE || !aff_mentions(&fact.form, &value)) {
            continue;
        }
        AffForm next = {.c = fact.form.c};
        bool valid = true;
        for (int j = 0; j < fact.form.n && valid; j++) {
            const AffAtom* atom = &fact.form.atoms[j];
            long coeff = fact.form.coeff[j];
            // Substitute old x = new x + 1. Skip reads and modular atoms.
            valid = atom->kind < RP_WRAPPED_ATOM && rp_atom_untouched(atom, guard)
                && aff_add_term(&next, atom, coeff)
                && (!aff_atom_eq(atom, &value) || !__builtin_add_overflow(next.c, coeff, &next.c));
        }
        if (valid) {
            fact.form = next;
            rp_facts_add(translated, &fact);
        }
    }
}

static bool rp_row_count(Node* rhs, AffForm* count) {
    rhs = rp_unwrap_copy(rhs);
    // prelude の read_ints2(h, w) は、各行を read_ints(w) = [0; w] で作る
    // （`>> g[h][w]` の展開先）。どの行の長さも w
    if (rhs && rhs->kind == ND_FUNCALL) {
        Function* fn = rhs->func;
        long constant;
        Node* width = rhs->args && rhs->args->next && !rhs->args->next->next
            ? rhs->args->next : NULL;
        return fn && fn->from_prelude && !fn->klass && fn->len == 10
            && !memcmp(fn->name, "read_ints2", 10) && width
            && (rp_slot(width) || const_int_value(width, &constant))
            && aff_form_of_expr(width, count);
    }
    if (!rhs || rhs->kind != ND_NEWARRAY) {
        return false;
    }
    Node* row = rp_unwrap_copy(rhs->left_child);
    Node* size = row && row->kind == ND_NEWARRAY ? row->right_child : NULL;
    long constant;
    return size && row->type->elem->kind == TY_INT
        && (rp_slot(size) || const_int_value(size, &constant))
        && aff_form_of_expr(size, count);
}

static void rp_transfer_assign(Node* stmt, RpFacts* facts, const RpEffects* guard) {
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
        bool clamped = false;
        int kind = -1;
        AffForm f;
        if (rhs && rhs->type) {
            if (rhs->type->kind == TY_INT) {
                kind = 0;
                have = aff_expr(rhs, &f, stmt->proof_safe_capture);
                Node* divisor = rp_mod_divisor(rhs);
                if (divisor) {
                    RpHyp hyp = {0};
                    RpBounds bounds = {facts, guard, NULL, &hyp};
                    AffForm hi;
                    kind = RP_REMAINDER;
                    have = aff_form_of_expr(divisor, &f)
                        && rp_safe_affine(divisor, &bounds)
                        && rp_positive_divisor(&f, &bounds, &hi);
                }
            } else if (rhs->kind == ND_FUNCALL && !rhs->left_child
                    && rp_named_method_of(rhs, "dsu", "__init__") && rhs->args && !rhs->args->next) {
                kind = RP_DSU_COUNT;
                have = aff_form_of_expr(rhs->args, &f);
            } else if (rhs->type->kind == TY_ARRAY) {
                kind = 1;
                have = rp_len_form_of_rhs(rhs, &f, &clamped);
                if (!have) {
                    have = rp_prefix_slice_length(rp_unwrap_copy(rhs), facts, guard, &f);
                }
            }
        }
        if (rhs && rhs->kind == ND_MEMBER && rp_named_method(rhs, "cumsum")
                && have && rp_same_slot(target, rhs->left_child)) {
            int fi = rp_facts_find(facts, &key, AFF_LEN);
            if (fi >= 0) {
                f = rp_fact_at(facts, fi)->form;
                clamped = rp_fact_at(facts, fi)->clamped;
            }
        }
        if (have) {
            AffForm expanded;
            int budget = RP_EXPANSION_LIMIT;
            have = rp_expand(&expanded, &f, facts, guard, NULL, &budget);
            // 展開前の依存先も維持する。安全な定数化だけは保存する。
            if (have && kind != RP_REMAINDER && expanded.n == 0) {
                f = expanded;
                if (clamped) {
                    f.c = f.c < 0 ? 0 : f.c;
                    clamped = false;
                }
            }
            if (have && clamped) {
                long min;
                RpHyp hyp = {0};
                RpBounds bounds = {facts, guard, NULL, &hyp};
                if ((rp_fits_int(&expanded) && aff_lower_bound(&expanded, &min) && min >= 0)
                        || (rp_fits_at(&expanded, &bounds)
                            && rp_ge(&expanded, &(AffForm){0}, &bounds))) {
                    clamped = false;
                }
            }
            if (have && kind == AFF_VAR && !rp_fits_int(&expanded)) {
                kind = RP_WRAP;
            }
            if (have && kind != RP_REMAINDER && !rp_subst_key(&f, facts, &key)) {
                have = false;
            }
        }
        RpFacts copied_bounds;
        rp_facts_init(&copied_bounds);
        if (rhs && rhs->type && rhs->type->kind == TY_INT) {
            rp_transfer_decrement(&key, rhs, facts, guard, &copied_bounds);
        }
        AffForm columns, expanded_columns;
        int row_budget = RP_EXPANSION_LIMIT;
        bool rectangular = rp_safe_read_slot(target) && !stmt->no_bind_copy
            && rp_row_count(rhs, &columns)
            && rp_expand(&expanded_columns, &columns, facts, guard, NULL, &row_budget);
        if (rhs && rhs->type && rhs->type->kind == TY_INT
                && (rhs->kind == ND_LVAR || rhs->kind == ND_GVAR)) {
            RpKey source = rp_key_of_node(rhs);
            AffAtom old = rp_var_atom(&source);
            AffAtom value = rp_var_atom(&key);
            if (rp_atom_untouched(&old, guard)) {
                for (int i = 0; i < facts->n; i++) {
                    RpFact fact = *rp_fact_at(facts, i);
                    if ((fact.kind != RP_GE && fact.kind != RP_NE)
                            || !aff_mentions(&fact.form, &old)
                            || (!rp_key_eq(&source, &key)
                                && rp_form_mentions_key(&fact.form, &key))) {
                        continue;
                    }
                    for (int j = 0; j < fact.form.n; j++) {
                        if (aff_atom_eq(&fact.form.atoms[j], &old)) {
                            fact.form.atoms[j] = value;
                            break;
                        }
                    }
                    aff_canon(&fact.form);
                    rp_facts_add(&copied_bounds, &fact);
                }
            }
        }
        Node* base = rp_element_base(rhs);
        if (base) {
            RpKey array = rp_key_of_node(base);
            AffAtom value = rp_var_atom(&key);
            for (int i = 0; i < facts->n; i++) {
                RpFact translated = {.kind = RP_GE};
                if (rp_element_form(rp_fact_at(facts, i), &array, &value, guard, &translated.form)) {
                    rp_facts_add(&copied_bounds, &translated);
                }
            }
        }
        rp_facts_drop_key(facts, &key);
        for (int i = 0; i < copied_bounds.n; i++) {
            rp_facts_share(facts, &copied_bounds, i);
        }
        rp_facts_dispose(&copied_bounds);
        if (have) {
            rp_facts_set(facts, &key, kind, &f, clamped);
        }
        if (rectangular) {
            rp_facts_set(facts, &key, RP_ROW_COUNT, &columns, false);
        }
        return;
    }
    // 添え字・フィールドへの書き込みは、根の変数の長さを変えない
}

static bool rp_access_forms(Node* e, const RpEffects* guard, AffForm* len,
                            AffForm* index) {
    Node* base = e->left_child;
    if (!base || !base->type || base->type->kind != TY_ARRAY
            || (base->kind != ND_LVAR && base->kind != ND_GVAR)) {
        return false;
    }
    RpKey key = rp_key_of_node(base);
    AffAtom length = rp_len_atom(&key);
    AffForm raw;
    if (!rp_atom_untouched(&length, guard) || !aff_expr(e->right_child, &raw, true)) {
        return false;
    }
    for (int i = 0; i < raw.n; i++) {
        if (!rp_atom_untouched(&raw.atoms[i], guard)) {
            return false;
        }
    }
    aff_const(len, 0);
    return aff_add_term(len, &length, 1) && rp_value_form(index, &raw);
}

// The prelude DSU constructor fixes the parent count. Both find calls
// in same evaluate their initial parent access before returning a bool.
static void rp_record_dsu_same(Node* call, RpFacts* facts, const RpEffects* guard) {
    Node* recv = call->left_child;
    if (guard->changes_dsu_length || guard->drops_globals
            || !rp_named_method_of(call, "dsu", "same") || !recv
            || (recv->kind != ND_LVAR && recv->kind != ND_GVAR)) {
        return;
    }
    RpKey key = rp_key_of_node(recv);
    AffAtom receiver = rp_var_atom(&key);
    int fi = rp_facts_find(facts, &key, RP_DSU_COUNT);
    if (fi < 0 || !rp_atom_untouched(&receiver, guard)) {
        return;
    }
    AffForm count = rp_fact_at(facts, fi)->form;
    AffForm indices[2], len, neg_len;
    Node* a = call->args;
    Node* b = a ? a->next : NULL;
    int budget = RP_EXPANSION_LIMIT;
    AffForm stable;
    if (!b || b->next || !rp_expand(&stable, &count, facts, guard, NULL, &budget)
            || !rp_fits_int(&stable) || !aff_form_of_expr(a, &indices[0])
            || !aff_form_of_expr(b, &indices[1])) {
        return;
    }
    for (int i = 0; i < 2; i++) {
        if (!rp_value_form(&indices[i], &indices[i])) {
            return;
        }
        budget = RP_EXPANSION_LIMIT;
        if (!rp_expand(&stable, &indices[i], facts, guard, NULL, &budget)) {
            return;
        }
    }
    // A normal return establishes a positive count, so the constructor's
    // clamp is inactive. Either sign of index must still be supported.
    len = count;
    neg_len = count;
    if (!aff_scale(&neg_len, -1)) {
        return;
    }
    rp_assume_ge(facts, &len, &(AffForm){.c = 1}, false);
    for (int i = 0; i < 2; i++) {
        rp_assume_ge(facts, &len, &indices[i], true);
        rp_assume_ge(facts, &indices[i], &neg_len, false);
    }
}

// Record accesses that necessarily completed. The whole expression's effects
// guard both operands against writes before or after the actual check.
static void rp_record_accesses(Node* e, RpFacts* facts, const RpEffects* guard) {
    if (!e || guard->clear_all) {
        return;
    }
    switch (e->kind) {
    case ND_INDEX: {
        AffForm len, index, neg_len;
        if (rp_access_forms(e, guard, &len, &index)) {
            rp_assume_ge(facts, &len, &index, true);
            // A nonnegative access that completed requires a positive
            // generated length, so the count was not clamped to zero.
            const AffForm* found = rp_clamped_count(&len, facts, guard);
            if (found) {
                AffForm count = *found, value;
                if (index.n == 0 && index.c >= 0 && rp_value_form(&value, &count)) {
                    rp_assume_ge(facts, &value, &index, true);
                }
                if (count.n == 1 && count.coeff[0] == 1
                        && count.atoms[0].kind == AFF_VAR && count.c >= 0) {
                    // Adding a nonnegative constant to one int can wrap only
                    // into negative values. A successful read excludes that.
                    rp_assume_ge(facts, &len, &count, false);
                    rp_assume_ge(facts, &count, &len, false);
                    AffForm var = count;
                    var.c = 0;
                    rp_assume_ge(facts, &var, &(AffForm){.c = 1 - count.c}, false);
                }
            }
            rp_assume_ge(facts, &len, &(AffForm){.c = 1}, false);
            if (index.n == 0 && index.c < 0 && index.c > LONG_MIN) {
                AffForm required = {.c = -index.c};
                rp_assume_ge(facts, &len, &required, false);
            }
            neg_len = len;
            if (aff_scale(&neg_len, -1)) {
                rp_assume_ge(facts, &index, &neg_len, false);
            }
        }
        break;
    }
    case ND_BINOP:
        if (e->op.binop == OP_AND || e->op.binop == OP_OR) {
            rp_record_accesses(e->left_child, facts, guard);
            return;
        }
        break;
    case ND_MINMAX:
    case ND_FUNCALL:
    case ND_MCALL:
    case ND_VCALL:
        if (e->debug_call || e->lit_id > 0) {
            return;
        }
        if (e->kind == ND_MCALL) {
            rp_record_dsu_same(e, facts, guard);
        }
        for (Node* arg = e->args; arg; arg = arg->next) {
            rp_record_accesses(arg, facts, guard);
        }
        break;
    case ND_ASSIGN:
        // The compound-update lowering has its own evaluation order.
        if (e->opassign_hoisted) {
            return;
        }
        break;
    case ND_UNARY:
    case ND_LEN:
    case ND_COPY:
    case ND_WIDEN:
        break;
    default:
        return;
    }
    rp_record_accesses(e->left_child, facts, guard);
    rp_record_accesses(e->right_child, facts, guard);
}

// Once the dominating access completes, it has completed on iteration
// zero too. This proof applies to inclusive ranges starting at lo.
static void rp_record_first_read(Node* evaluated, RpFacts* facts, const RpCtx* ctxs,
                                 const RpEffects* guard) {
    const RpCtx* ctx = ctxs;
    if (!ctx || !ctx->first_read || rp_first_eager_read(evaluated) != ctx->first_read) {
        return;
    }
    Node* read = ctx->first_read;
    AffForm len, idx, signed_idx;
    if (!rp_access_forms(read, guard, &len, &signed_idx)
            || !rp_form_stable(&len, ctx) || !aff_form_of_expr(read->right_child, &idx)) {
        return;
    }
    long k = 0;
    for (int i = 0; i < idx.n; i++) {
        if (aff_atom_eq(&idx.atoms[i], &ctx->var)) {
            k = idx.coeff[i];
            break;
        }
    }
    if (!k || !aff_add_term(&idx, &ctx->var, -k) || !rp_form_stable(&idx, ctx)
            || !aff_add_scaled(&idx, &idx, 1, &ctx->lo, k)
            || !rp_value_form(&signed_idx, &idx)) {
        return;
    }
    const AffForm* generated = rp_clamped_count(&len, facts, guard);
    if (generated && generated->n == 1 && generated->coeff[0] == 1
            && generated->atoms[0].kind == AFF_VAR && generated->c >= 0
            && rp_form_stable(generated, ctx)) {
        AffForm count = *generated;
        rp_assume_ge(facts, &count, &signed_idx, true);
    }
}

static bool rp_comparison_form(Node* operand, const RpBounds* bounds,
                               AffForm* value, AffForm* exact) {
    // Chain lowering saves the middle operand in a synthesized local.
    if (operand->kind == ND_ASSIGN && (!operand->tok || operand->proof_safe_capture)) {
        operand = operand->right_child;
    }
    if (!operand || !operand->type || operand->type->kind != TY_INT) {
        return false;
    }
    AffForm raw, expanded;
    int budget = RP_EXPANSION_LIMIT;
    if (!aff_expr(operand, &raw, true)
            || !rp_expand(&expanded, &raw, bounds->facts, bounds->guard, NULL, &budget)
            || !rp_value_form(value, &raw)) {
        return false;
    }
    *exact = rp_fits_at(&expanded, bounds) ? expanded : *value;
    return true;
}

static void rp_branch_compare(Node* cond, RpFacts* yes, RpFacts* no,
                              const RpEffects* guard) {
    BinOp op = cond->op.binop;
    if (op != OP_LT && op != OP_LE && op != OP_EQ && op != OP_NE) {
        return;
    }
    AffForm lhs[2], rhs[2];
    RpHyp hyp = {0};
    RpBounds bounds = {yes, guard, NULL, &hyp};
    if (!rp_comparison_form(cond->left_child, &bounds, &lhs[0], &lhs[1])
            || !rp_comparison_form(cond->right_child, &bounds, &rhs[0], &rhs[1])) {
        return;
    }
    for (int i = 0; i < 2; i++) {
        if (op == OP_LT || op == OP_LE) {
            rp_assume_ge(yes, &rhs[i], &lhs[i], op == OP_LT);
            rp_assume_ge(no, &lhs[i], &rhs[i], op == OP_LE);
        } else {
            RpFacts* equal = op == OP_EQ ? yes : no;
            RpFacts* unequal = op == OP_EQ ? no : yes;
            rp_assume_ge(equal, &lhs[i], &rhs[i], false);
            rp_assume_ge(equal, &rhs[i], &lhs[i], false);
            // Lengths are nonnegative, so a nonzero length is positive.
            if (lhs[i].n == 0 && lhs[i].c == 0) {
                AffForm swap = lhs[i];
                lhs[i] = rhs[i];
                rhs[i] = swap;
            }
            if (rhs[i].n == 0 && rhs[i].c == 0 && lhs[i].c == 0
                    && lhs[i].n == 1 && lhs[i].coeff[0] == 1
                    && lhs[i].atoms[0].kind == AFF_LEN) {
                rp_assume_ge(unequal, &lhs[i], &rhs[i], true);
            }
        }
    }
}

static void rp_condition(Node* e, const RpFacts* in, RpCtx* ctxs,
                         RpFacts* yes, RpFacts* no) {
    if (in->unreachable || e->kind == ND_BOOL) {
        rp_facts_copy(yes, in);
        rp_facts_copy(no, in);
        if (e->kind == ND_BOOL) {
            (e->val ? no : yes)->unreachable = true;
        }
        return;
    }
    if (e->kind == ND_UNARY && e->op.unop == OP_NOT) {
        rp_condition(e->left_child, in, ctxs, no, yes);
        return;
    }
    if (e->kind == ND_BINOP && (e->op.binop == OP_AND || e->op.binop == OP_OR)) {
        bool is_and = e->op.binop == OP_AND;
        RpFacts left_yes, left_no, other;
        rp_condition(e->left_child, in, ctxs, &left_yes, &left_no);
        if (is_and) {
            rp_condition(e->right_child, &left_yes, ctxs, yes, &other);
            rp_flow_join(no, &left_no, &other);
            rp_facts_dispose(&left_yes);
        } else {
            rp_condition(e->right_child, &left_no, ctxs, &other, no);
            rp_flow_join(yes, &left_yes, &other);
            rp_facts_dispose(&left_no);
        }
        return;
    }
    RpEffects eff = {0};
    rp_scan_expr(e, &eff);
    rp_mark_expr(e, in, ctxs, &eff);
    rp_facts_copy(yes, in);
    rp_apply_effects(yes, &eff);
    rp_record_accesses(e, yes, &eff);
    if (e->kind == ND_BINOP && !eff.clear_all) {
        Node* operands[] = {e->left_child, e->right_child};
        for (int i = 0; i < 2; i++) {
            Node* store = operands[i];
            if (store->kind == ND_ASSIGN && (!store->tok || store->proof_safe_capture) && store->left_child
                    && store->left_child->kind == ND_LVAR) {
                rp_transfer_assign(store, yes, &eff);
            }
        }
    }
    rp_facts_copy(no, yes);
    for (int i = 0; i < rp_collection_count; i++) {
        RpCollection* c = &rp_collections[i];
        if (c->kind == RP_QUEUE && rp_collection_method(c, e, "__bool__") && !e->args) {
            rp_facts_add(yes, &(RpFact){.key = c->key, .kind = RP_NONEMPTY});
        }
    }
    if (e->kind == ND_BINOP && !eff.clear_all) {
        rp_branch_compare(e, yes, no, &eff);
    }
}

// ---- 文の歩行（事実の伝播と印付け） ----
static bool rp_walk_stmts(Node* chain, RpFacts* facts, RpCtx* ctxs) {
    for (Node* s = chain; s; s = s->next) {
        if (!rp_walk_stmt(s, facts, ctxs)) {
            return false;
        }
    }
    return true;
}

// Prove i >= 0 inductively for the single trailing increment pattern.
static void rp_while_counter(Node* stmt, const RpFacts* entry, RpFacts* head) {
    Node* cond = stmt->cond;
    if (stmt->rl_proof || cond->kind != ND_BINOP || cond->op.binop != OP_LT
            || cond->left_child->kind != ND_LVAR || cond->right_child->kind != ND_LEN
            || stmt->then->kind != ND_BLOCK) {
        return;
    }
    Node* base = cond->right_child->left_child;
    if (!base || !base->type || base->type->kind != TY_ARRAY
            || (base->kind != ND_LVAR && base->kind != ND_GVAR)) {
        return;
    }
    RpKey key = rp_key_of_node(cond->left_child);
    AffAtom at = rp_var_atom(&key);
    RpEffects other = {0};
    rp_scan_expr(cond, &other);
    rp_scan_args(stmt->then->drop_frees, &other);
    Node* last = stmt->then->body;
    if (stmt->inc) {
        // C 形式 for: update が唯一の増分で、本体全体は i に触れてはならない
        if (stmt->inc->next) {
            return;
        }
        rp_scan_expr(stmt->then, &other);
        last = stmt->inc;
    } else {
        while (last && last->next) {
            rp_scan_expr(last, &other);
            last = last->next;
        }
    }
    if (!last || last->kind != ND_ASSIGN || last->left_child->kind != ND_LVAR
            || last->left_child->offset != key.off || rp_aliasable_slot(last->left_child)
            || !rp_atom_untouched(&at, &other)) {
        return;
    }
    AffForm start, step, zero = {0};
    aff_const(&start, 0);
    aff_add_term(&start, &at, 1);
    if (!aff_combine(&step, &start, &(AffForm){.c = 1}, 1)) {
        return;
    }
    AffForm rhs;
    if (!aff_form_of_expr(last->right_child, &rhs) || !aff_eq(&rhs, &step)) {
        return;
    }
    RpEffects clean = {0};
    RpHyp hyp = {0};
    RpBounds bounds = {entry, &clean, NULL, &hyp};
    int budget = RP_EXPANSION_LIMIT;
    AffForm expanded;
    if (rp_expand(&expanded, &start, entry, &clean, NULL, &budget)
            && rp_ge(&expanded, &zero, &bounds)) {
        // On the true edge i < a.len, so i + 1 cannot overflow. An
        // earlier continue skips the increment and also preserves i >= 0.
        rp_assume_ge(head, &start, &zero, false);
    }
}

// Start from entry and descend by intersection with the back edge. Loops
// containing continue use the effect summary for their additional back edges.
static void rp_loop_head(Node* stmt, const RpFacts* entry, RpFacts* head,
                         RpCtx* ctxs) {
    RpFacts candidate;
    rp_facts_copy(&candidate, entry);
    rp_solving_loop++;
    for (int round = 0; round < 8; round++) {
        RpFacts body, done, next;
        rp_condition(stmt->cond, &candidate, ctxs, &body, &done);
        rp_facts_dispose(&done);
        if (rp_walk_stmt(stmt->then, &body, ctxs)
                && rp_walk_stmts(stmt->inc, &body, ctxs)) {
            rp_facts_meet(&next, &candidate, &body);
        } else {
            rp_facts_copy(&next, &candidate);
        }
        rp_facts_dispose(&body);
        bool stable = candidate.n == next.n;
        rp_facts_dispose(&candidate);
        candidate = next;
        if (stable) {
            rp_facts_dispose(head);
            *head = candidate;
            rp_solving_loop--;
            return;
        }
    }
    rp_facts_dispose(&candidate);
    rp_solving_loop--;
}

// A single final append per iteration gives an exact length on normal
// loop exit. For a unit update, early exits only reduce the update count.
static void rp_counted_updates(Node* stmt, const RpFacts* entry, RpFacts* exit,
                               Node* user_body) {
    bool string_scan = stmt->proof_string_scan_body != NULL;
    if ((!stmt->rl_proof && !string_scan) || stmt->rl_incl || !user_body || user_body->next
            || user_body->kind != ND_BLOCK || user_body->drop_frees) {
        return;
    }
    AffForm count = stmt->rl_hi;
    if (!aff_eq(&stmt->rl_lo, &(AffForm){0})) {
        return;
    }
    RpEffects other = {0};
    rp_scan_expr(stmt->cond, &other);
    rp_scan_args(stmt->then->drop_frees, &other);
    Node* prefix = stmt->then->body;
    for (; prefix && prefix != user_body; prefix = prefix->next) {
        rp_scan_expr(prefix, &other);
    }
    if (!prefix) {
        return;
    }
    Node* last = user_body->body;
    while (last && last->next) {
        rp_scan_expr(last, &other);
        last = last->next;
    }
    if (!last) {
        return;
    }
    if (string_scan && last->kind == ND_IF && !last->els && last->then
            && last->then->kind == ND_BLOCK && !last->then->drop_frees
            && last->then->body && !last->then->body->next) {
        rp_scan_expr(last->cond, &other);
        last = last->then->body;
    }
    bool append = last->kind == ND_APPEND && last->append_checked;
    Node* target = last->left_child;
    if ((!append && last->kind != ND_ASSIGN) || !target
            || (target->kind != ND_LVAR && target->kind != ND_GVAR)
            || rp_aliasable_slot(target)) {
        return;
    }
    RpKey key = rp_key_of_node(target);
    AffAtom slot = append ? rp_len_atom(&key) : rp_var_atom(&key);
    rp_scan_args(last->args, &other);
    RpHyp hyp = {0};
    RpBounds bounds = {entry, &other, NULL, &hyp};
    AffForm expanded, initial;
    int budget = RP_EXPANSION_LIMIT;
    if (!rp_atom_untouched(&slot, &other)
            || rp_form_mentions_key(&count, &key)
            || !rp_expand(&expanded, &count, entry, &other, NULL, &budget)
            || !rp_fits_at(&expanded, &bounds)) {
        return;
    }
    AffForm value = {.n = 1, .atoms = {slot}, .coeff = {1}};
    AffForm zero = {0};
    if (!rp_expand(&initial, &value, entry, &other, NULL, &budget)) {
        return;
    }
    if (append) {
        if (stmt->rl_counter && !other.has_break && !other.has_continue
                && aff_eq(&initial, &zero)) {
            rp_facts_set(exit, &key, AFF_LEN, &count, true);
        }
        return;
    }
    if (!string_scan && !rp_ge(&expanded, &zero, &bounds)) {
        return;
    }
    AffForm rhs, up, down;
    if (!aff_form_of_expr(last->right_child, &rhs)
            || !aff_combine(&up, &value, &(AffForm){.c = 1}, 1)
            || !aff_combine(&down, &value, &(AffForm){.c = 1}, -1)) {
        return;
    }
    if ((aff_eq(&initial, &zero) && aff_eq(&rhs, &up))
            || (aff_eq(&initial, &expanded) && aff_eq(&rhs, &down))) {
        // Both directions stay in [0,count] during at most count updates.
        rp_assume_ge(exit, &value, &zero, false);
        rp_assume_ge(exit, &count, &value, false);
    }
}

// For j in an ascending 1..=k, a leading break on n <= i+j
// makes 1 <= i+j <= n inductive when an outer counter gives 0 <= i < n.
static bool rp_guarded_sum(Node* first, const RpCtx* inner, const RpFacts* facts,
                           AffForm* value) {
    if (!first || first->kind != ND_IF || first->els || !inner->incl
            || !aff_eq(&inner->lo, &(AffForm){.c = 1}) || !first->cond
            || first->cond->kind != ND_BINOP || first->cond->op.binop != OP_LE) {
        return false;
    }
    Node* leave = first->then;
    if (leave && leave->kind == ND_BLOCK && !leave->drop_frees) {
        leave = leave->body;
    }
    if (!leave || leave->next || leave->kind != ND_BREAK || exit_depth_of(leave) != 1) {
        return false;
    }
    AffForm limit, sum;
    if (!aff_form_of_expr(first->cond->left_child, &limit)
            || !aff_form_of_expr(first->cond->right_child, &sum)
            || sum.c != 0 || sum.n != 2 || sum.coeff[0] != 1 || sum.coeff[1] != 1
            || !aff_mentions(&sum, &inner->var) || !rp_form_stable(&inner->hi, inner)
            || !rp_form_stable(&limit, inner)) {
        return false;
    }
    RpHyp hyp = {0};
    RpBounds bounds = {facts, inner->effects, NULL, &hyp};
    if (!rp_fits_at(&inner->hi, &bounds)
            || !rp_ge(&inner->hi, &(AffForm){.c = 1}, &bounds)) {
        return false;
    }
    for (const RpCtx* outer = inner->next; outer; outer = outer->next) {
        if (outer->counter && aff_eq(&outer->lo, &(AffForm){0})
                && aff_eq(&outer->hi, &limit) && aff_mentions(&sum, &outer->var)
                && rp_form_stable(&limit, outer) && rp_fits_at(&limit, &bounds)
                && rp_atom_stable(&outer->var, inner)) {
            return rp_value_form(value, &sum);
        }
    }
    return false;
}

// The live array loop reads ordinal k, advances it, and writes back to
// k before testing the length again. Accept only a single unit decrement
// and that generated writeback. There is no other exit from the body.
static void rp_array_decrement(Node* loop, const RpFacts* entry, RpFacts* exit) {
    Node* source = loop->proof_array_source;
    if (!source || !rp_safe_read_slot(source) || !source->type
            || source->type->kind != TY_ARRAY || source->type->elem->kind != TY_INT) {
        return;
    }
    RpKey array = rp_key_of_node(source);
    if (rp_keyset_has(&rp_escaped, &array)) {
        return;
    }
    Node* bind = loop->then->body;
    Node* advance = bind->next;
    Node* body = advance->next;
    Node* writeback = body ? body->next : NULL;
    if (!body || body->kind != ND_BLOCK || body->drop_frees
            || loop->then->drop_frees || !writeback || writeback->next
            || writeback->kind != ND_ASSIGN || writeback->reresolve
            || writeback->left_child->kind != ND_INDEX
            || !writeback->left_child->idx_trusted
            || !rp_slot_key(writeback->left_child->left_child,
                            &(RpKey){.off = loop->complexity_iter_off})) {
        return;
    }
    Node* ordinal = writeback->left_child->right_child;
    long amount;
    if (ordinal->kind != ND_BINOP || ordinal->op.binop != OP_SUB
            || !rp_same_slot(ordinal->left_child, advance->left_child)
            || !const_int_value(ordinal->right_child, &amount) || amount != 1) {
        return;
    }
    Node* decrement = body->body;
    Node* variable = bind->left_child;
    if (!decrement || decrement->next || decrement->kind != ND_ASSIGN
            || !rp_same_slot(decrement->left_child, variable)
            || !rp_same_slot(writeback->right_child, variable)
            || !rp_safe_read_slot(variable)) {
        return;
    }
    RpKey key = rp_key_of_node(variable);
    Node* rhs = decrement->right_child;
    if (rp_keyset_has(&rp_escaped, &key) || rhs->kind != ND_BINOP || rhs->op.binop != OP_SUB
            || !rp_same_slot(rhs->left_child, variable)
            || !const_int_value(rhs->right_child, &amount) || amount != 1) {
        return;
    }
    RpEffects clean = {0}, effects = {0};
    RpHyp hyp = {0};
    RpBounds bounds = {entry, &clean, NULL, &hyp};
    if (!rp_element_enclosed(source, &(AffForm){.c = 1}, true, &bounds)) {
        return;
    }
    rp_scan_expr(loop->then, &effects);
    rp_scan_expr(loop->cond, &effects);
    for (int i = 0; i < entry->n; i++) {
        RpFact fact = *rp_fact_at(entry, i);
        AffForm translated;
        // If before >= L then after >= L-1, and likewise for the upper
        // bound. Dependencies on slots written by the loop are excluded.
        if (!rp_element_form(&fact, &array, &rp_element_value, &effects, &translated)) {
            continue;
        }
        for (int j = 0; j < translated.n; j++) {
            if (aff_atom_eq(&translated.atoms[j], &rp_element_value)
                    && aff_add_scaled(&fact.form, &translated, 1,
                                      &(AffForm){.c = 1}, translated.coeff[j])) {
                rp_facts_add(exit, &fact);
                break;
            }
        }
    }
}

// 範囲ループの端の周は、ループに入れば必ず実行される。本体が添え字を
// 必ず読み書きする単文で、端の値で添え字が範囲外になると言えれば
// エラーにする。途中の周だけの範囲外や、空かもしれないループは扱わない。
static void rp_check_loop_ends(Node* loop, const RpFacts* facts, const RpCtx* ctx) {
    Node* stmt = loop->then->body->next;
    if (stmt && stmt->kind == ND_BLOCK && !stmt->next) {
        stmt = stmt->body;
    }
    if (!stmt || stmt->next || stmt->kind == ND_RETURN) {
        return;
    }
    Node* access = bounds_access(stmt);
    Node* base = NULL;
    Node* index = NULL;
    long value;
    // 単純な値の格納と複合代入も、対象の添え字を必ず使う
    if (stmt->kind == ND_ASSIGN && stmt->left_child->kind == ND_INDEX) {
        Node* rhs = stmt->right_child;
        if (stmt->opassign_hoisted && rhs->kind == ND_BINOP) {
            rhs = rhs->right_child;
        }
        if (bounds_var(rhs) || const_int_value(rhs, &value)) {
            access = stmt->left_child;
        }
    }
    if (stmt->opassign_hoisted && access == stmt->left_child) {
        // 複合代入は配列と添え字が退避代入に包まれている
        if (access->left_child->kind != ND_ASSIGN || access->right_child->kind != ND_ASSIGN) {
            return;
        }
        base = access->left_child->right_child;
        index = access->right_child->right_child;
    } else if (!bounds_index_parts(access, &base, &index)) {
        return;
    }
    if (!base->type || base->type->kind != TY_ARRAY || !rp_slot(base)) {
        return;
    }
    const RpEffects* body = ctx->effects;
    RpKey key = rp_key_of_node(base);
    AffAtom length = rp_len_atom(&key);
    AffForm raw_len = {0}, raw_idx, len, idx, lo, hi;
    aff_add_term(&raw_len, &length, 1);
    int budget = RP_EXPANSION_LIMIT;
    if (body->clear_all || !aff_form_of_expr(index, &raw_idx)
            || !rp_expand(&len, &raw_len, facts, body, NULL, &budget)
            || !rp_expand(&idx, &raw_idx, facts, body, &ctx->var, &budget)
            || !rp_expand(&lo, &ctx->lo, facts, body, NULL, &budget)
            || !rp_expand(&hi, &ctx->hi, facts, body, NULL, &budget)) {
        return;
    }
    RpHyp hyp = {0};
    RpBounds bounds = {facts, body, NULL, &hyp};

    // 必ず反復される両端の値。..= は lo と hi、.. は向きによらず
    // 小さい方と「大きい方 - 1」
    AffForm one = {.c = 1}, above, ends[2] = {lo, hi};
    if (ctx->counter) {
        if (!rp_ge(&hi, &one, &bounds) || !aff_combine(&ends[1], &hi, &one, -1)) {
            return;
        }
    } else if (!ctx->incl) {
        if (aff_combine(&above, &lo, &one, 1) && rp_ge(&hi, &above, &bounds)) {
            if (!aff_combine(&ends[1], &hi, &one, -1)) {
                return;
            }
        } else if (aff_combine(&above, &hi, &one, 1) && rp_ge(&lo, &above, &bounds)) {
            if (!aff_combine(&ends[0], &lo, &one, -1)) {
                return;
            }
        } else {
            return;
        }
    }

    // 生成長 max(0, count) の配列は、添え字が count 以上なら範囲外
    // （count が負なら空なので、どの添え字も範囲外）
    AffForm count;
    const AffForm* made = rp_clamped_count(&len, facts, body);
    if (made && !rp_expand(&count, made, facts, body, NULL, &budget)) {
        made = NULL;
    }
    AffForm var = {0};
    aff_add_term(&var, &ctx->var, 1);
    long k = 0;
    for (int i = 0; i < idx.n; i++) {
        if (aff_atom_eq(&idx.atoms[i], &ctx->var)) {
            k = idx.coeff[i];
        }
    }
    for (int e = 0; e < 2; e++) {
        AffForm at, below, minus_one = {.c = -1};
        if (!aff_add_scaled(&at, &idx, 1, &var, -k)
                || !aff_add_scaled(&at, &at, 1, &ends[e], k)
                || !rp_fits_at(&at, &bounds)) {
            continue;
        }
        bool outside = rp_ge(&at, made ? &count : &len, &bounds);
        if (!outside && aff_add_scaled(&below, made ? &count : &len, -1, &minus_one, 1)) {
            outside = rp_ge(&below, &at, &bounds)
                && (!made || rp_ge(&minus_one, &at, &bounds));
        }
        long start, end;
        if (!outside || !index_span(access, index, &start, &end)) {
            continue;
        }
        if (ends[e].n == 0 && at.n == 0 && len.n == 0) {
            warn_index(access, index, at.c, len.c, &ends[e].c);
        } else {
            error_at(start, end,
                "ループ変数が範囲の端の値のとき、添え字は対象の範囲外です");
        }
        return;
    }
}

// `>> g[h][w]` の読み取りループは、各行を長さ max(0, w) の配列として作り直し、
// 要素を読むだけ（break も無い）。終わった後は g が長方形で、列数は w の値
static void rp_input_rect_rows(Node* stmt, RpFacts* facts) {
    Node* target = stmt->input_rect_target;
    if (!target || !rp_slot(target) || !rp_safe_read_slot(target) || !target->type
            || target->type->kind != TY_ARRAY || target->type->elem->kind != TY_ARRAY
            || target->type->elem->elem->kind != TY_INT || facts->unreachable) {
        return;
    }
    RpKey key = rp_key_of_node(target);
    RpKey cols = {.off = stmt->input_rect_cols};
    AffAtom width = rp_var_atom(&cols);
    AffForm count = {0};
    if (aff_add_term(&count, &width, 1)) {
        rp_facts_set(facts, &key, RP_ROW_COUNT, &count, false);
    }
}

static void rp_loop(Node* stmt, RpFacts* facts, RpCtx* ctxs) {
    // 条件・本体で変わらない事実は、初回、すべての戻り辺、
    // break を含む脱出辺で共通する。
    RpFacts head;
    rp_facts_copy(&head, facts);
    RpEffects effects = {0};
    rp_scan_expr(stmt->cond, &effects);
    rp_scan_expr(stmt->then, &effects);
    // C 形式 for の update も毎周回で実行される書き込みとして数える
    rp_scan_args(stmt->inc, &effects);
    RpKey array_slot = {.off = stmt->complexity_iter_off};
    bool writes_capture = stmt->proof_array_source
        && (rp_touched(effects.elements, effects.nelements, &array_slot)
            || rp_touched(effects.vars, effects.nvars, &array_slot)
            || rp_touched(effects.lens, effects.nlens, &array_slot));
    if (writes_capture) {
        RpKey source = rp_key_of_node(stmt->proof_array_source);
        rp_touch(&effects, effects.elements, &effects.nelements, &source);
    }
    rp_apply_effects(&head, &effects);
    RpFacts condition, bf, done;
    rp_facts_copy(&condition, &head);
    if (rp_solving_loop < 2 && !effects.has_continue && !writes_capture) {
        rp_loop_head(stmt, facts, &condition, ctxs);
    }
    rp_while_counter(stmt, facts, &condition);
    rp_condition(stmt->cond, &condition, ctxs, &bf, &done);
    rp_facts_dispose(&condition);
    if (!stmt->rl_proof && !effects.has_break && !effects.has_continue
            && !writes_capture && !done.unreachable) {
        rp_facts_dispose(&head);
        head = done;
    } else {
        rp_facts_dispose(&done);
    }
    if (stmt->proof_array_source && !writes_capture) {
        RpKey array = rp_key_of_node(stmt->proof_array_source);
        int count = bf.n;
        for (int i = 0; i < count; i++) {
            RpFact fact = *rp_fact_at(&bf, i);
            if (rp_element_form(rp_fact_at(&bf, i), &array, &rp_element_value, &effects, &fact.form)) {
                fact.key = array_slot;
                rp_facts_add(&bf, &fact);
            }
        }
    }
    if (stmt->proof_enum_counter && stmt->complexity_live_length) {
        // Both generated counters start at zero, and their increments
        // precede the user body, including any continue from that body.
        RpKey counter = {.off = stmt->proof_enum_counter};
        AffAtom at = rp_var_atom(&counter), len = rp_len_atom(&array_slot);
        AffForm ordinal = {0}, length = {0}, zero = {0};
        aff_add_term(&ordinal, &at, 1);
        aff_add_term(&length, &len, 1);
        rp_assume_ge(&bf, &ordinal, &zero, false);
        rp_assume_ge(&bf, &length, &ordinal, true);
    }
    RpCtx ctx;
    RpEffects body_effects = {0};
    RpCtx* inner = ctxs;
    if (stmt->rl_proof || stmt->proof_comp_iter) {
        memset(&ctx, 0, sizeof(ctx));
        ctx.effects = &body_effects;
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
            rp_scan_args(user_body, &body_effects);
            rp_scan_args(body->drop_frees, &body_effects);
            // 合成の束縛文の中のループ変数への代入は走査対象外
            // （先頭文を除いたため）。利用者の代入は別途ここで見る
            ctx.var_stable = rp_atom_untouched(&ctx.var, &body_effects);
        }
        if (ctx.var_stable) {
            if (ctx.incl && !stmt->rl_reverse && !body_effects.has_continue
                    && aff_eq(&ctx.lo, &(AffForm){0}) && user_body
                    && user_body->kind == ND_BLOCK && user_body->body
                    && user_body->body->kind == ND_ASSIGN && !user_body->body->opassign_hoisted
                    && rp_form_stable(&ctx.hi, &ctx)) {
                ctx.first_read = rp_first_eager_read(user_body->body->right_child);
            }
            ctx.next = ctxs;
            inner = &ctx;
        }
    }
    // C 形式 for の update は本体の後（`continue` の飛び先でもある）に走る。
    // 本体が書く変数の事実を落とした状態で歩き、update の中の添え字も
    // 同じ規則で証明する（本体の途中で抜ける経路の事実は分からないため）
    RpFacts at_inc;
    bool walk_inc = stmt->inc != NULL;
    if (walk_inc) {
        RpEffects then_effects = {0};
        rp_scan_expr(stmt->then, &then_effects);
        rp_facts_copy(&at_inc, &bf);
        rp_apply_effects(&at_inc, &then_effects);
    }
    Node* block = stmt->then;
    Node* advance = block->kind == ND_BLOCK ? block->body : NULL;
    Node* user = advance ? advance->next : NULL;
    AffForm sum;
    if (inner != ctxs && !block->drop_frees && user && !user->next
            && user->kind == ND_BLOCK && rp_guarded_sum(user->body, inner, &bf, &sum)) {
        // Advance binds the induction variable afresh. Install the fact
        // after that binding so normal flow can invalidate it on writes.
        if (rp_walk_stmt(advance, &bf, ctxs)) {
            rp_assume_ge(&bf, &sum, &(AffForm){.c = 1}, false);
            rp_walk_stmt(user, &bf, inner);
        }
    } else {
        rp_walk_stmt(block, &bf, inner);
    }
    if (walk_inc) {
        rp_walk_stmts(stmt->inc, &at_inc, ctxs);
        rp_facts_dispose(&at_inc);
    }
    rp_facts_dispose(&bf);
    if (inner != ctxs && !rp_solving_loop && !rp_certifying && error_diag_count == 0
            && !rp_function->from_prelude) {
        rp_check_loop_ends(stmt, facts, &ctx);
    }
    if (writes_capture) {
        rp_array_decrement(stmt, facts, &head);
    }
    if (stmt->then->kind == ND_BLOCK && stmt->then->body) {
        Node* user_body = stmt->proof_string_scan_body
            ? stmt->proof_string_scan_body : stmt->then->body->next;
        rp_counted_updates(stmt, facts, &head, user_body);
    }
    // ループの後: 先頭の事実がそのまま成り立つ（0回実行も含む）
    rp_facts_dispose(facts);
    *facts = head;
    rp_input_rect_rows(stmt, facts);
}

static bool rp_constraint_operand(Node* operand, AffForm* form) {
    if (operand->kind == ND_CONSTRAINT_VALUE) {
        aff_const(form, 0);
        return aff_add_term(form, &rp_element_value, 1);
    }
    // Reuse the ordinary read identity and its write invalidation. A
    // constraint does not record a completed access or prove its index safe.
    return aff_expr(operand, form, true);
}

static bool rp_constraint_ge(const AffForm* a, const AffForm* b, const RpBounds* bounds) {
    AffForm lhs, rhs;
    int budget = RP_EXPANSION_LIMIT;
    return rp_ge(a, b, bounds)
        || (rp_expand(&lhs, a, bounds->facts, bounds->guard, NULL, &budget)
            && rp_expand(&rhs, b, bounds->facts, bounds->guard, NULL, &budget)
            && rp_fits_int(&lhs) && rp_fits_int(&rhs) && rp_ge(&lhs, &rhs, bounds));
}

// Difference constraints x-y+c >= 0 give an edge x -> y with weight c.
// An implicit zero vertex handles scalar bounds. A negative cycle is
// inconsistent even when the affine prover's bounded search misses it.
static bool rp_constraints_consistent(const RpFacts* facts, const RpKey* array) {
    int capacity = facts->n * 2 + 1;
    AffAtom* atoms = malloc(capacity * sizeof(*atoms));
    RpConstraintEdge* edges = malloc((facts->n + capacity * 2) * sizeof(*edges));
    int vertices = 1, count = 0;
    for (int i = 0; i < facts->n; i++) {
        const RpFact* fact = rp_fact_at(facts, i);
        if (fact->kind != RP_GE && !(array && fact->kind == RP_ELEMENT
                && rp_key_eq(array, &fact->key))) {
            continue;
        }
        const AffForm* f = &fact->form;
        if (rp_difference_edge(f, atoms, &vertices, &edges[count])) {
            count++;
        }
    }
    for (int i = 1; i < vertices; i++) {
        edges[count++] = (RpConstraintEdge){0, i, LONG_MAX};
        edges[count++] = (RpConstraintEdge){i, 0, atoms[i].kind == AFF_LEN ? 0 : -(__int128)LONG_MIN};
    }
    __int128* distances = calloc(vertices, sizeof(*distances));
    bool changed = false;
    for (int round = 0; round < vertices; round++) {
        changed = false;
        for (int i = 0; i < count; i++) {
            RpConstraintEdge edge = edges[i];
            __int128 next = distances[edge.from] + edge.weight;
            if (next < distances[edge.to]) {
                distances[edge.to] = next;
                changed = true;
            }
        }
        if (!changed) {
            break;
        }
    }
    free(distances);
    free(edges);
    free(atoms);
    return !changed;
}

static bool rp_constraint_add(RpFacts* facts, const RpKey* array,
                              const AffForm* hi, const AffForm* lo, bool strict) {
    RpFact fact = {.kind = RP_GE};
    RpHyp hyp = {0};
    RpEffects clean = {0};
    RpBounds bounds = {facts, &clean, NULL, &hyp};
    if (!array && ((hi->n == 0 && lo->n == 0
                    && (strict ? hi->c <= lo->c : hi->c < lo->c))
                || (strict && rp_constraint_ge(lo, hi, &bounds)))) {
        return false;
    }
    AffForm minimum;
    if (!strict && !array && aff_combine(&minimum, hi, &(AffForm){.c = 1}, 1)
            && rp_constraint_ge(lo, &minimum, &bounds)) {
        return false;
    }
    __int128 constant = (__int128)hi->c - lo->c - strict;
    if (!hi->n && !lo->n) {
        return array || constant >= 0;
    }
    if (constant > LONG_MAX || constant < LONG_MIN) {
        // At least one operand is a symbol, so crossing a signed endpoint
        // here makes this comparison either tautological or impossible.
        return array || constant > LONG_MAX;
    }
    fact.form = *hi;
    fact.form.c = constant;
    for (int i = 0; i < lo->n; i++) {
        aff_add_term(&fact.form, &lo->atoms[i], -lo->coeff[i]);
    }
    if (array) {
        // An empty array satisfies every element predicate. Keep these facts
        // attached to reads of that array instead of asserting them globally.
        if (!aff_mentions(&fact.form, &rp_element_value)) {
            return true;
        }
        fact.kind = RP_ELEMENT;
        fact.key = *array;
    } else if (fact.form.n == 0) {
        return fact.form.c >= 0;
    }
    if (!rp_facts_has(facts, &fact)) {
        rp_facts_add(facts, &fact);
    }
    return true;
}

static void rp_input_constraint(Node* stmt, RpFacts* facts) {
    RpKey key;
    RpKey* array = NULL;
    if (stmt->left_child) {
        if (stmt->left_child->kind != ND_LVAR && stmt->left_child->kind != ND_GVAR) {
            return;
        }
        key = rp_key_of_node(stmt->left_child);
        array = &key;
    }
    int before = facts->n;
    RpEffects clean = {0};
    RpHyp hyp = {0};
    RpBounds bounds = {facts, &clean, NULL, &hyp};
    bool ok = true;
    for (Node* cmp = stmt->body; cmp && ok; cmp = cmp->next) {
        AffForm lhs, rhs;
        if (!rp_constraint_operand(cmp->left_child, &lhs)
                || !rp_constraint_operand(cmp->right_child, &rhs)) {
            continue;
        }
        BinOp op = cmp->op.binop;
        if (op == OP_NE) {
            if (!array) {
                ok = !(aff_eq(&lhs, &rhs)
                    || (rp_constraint_ge(&lhs, &rhs, &bounds)
                        && rp_constraint_ge(&rhs, &lhs, &bounds)));
                RpFact fact = {.kind = RP_NE};
                if (ok && aff_combine(&fact.form, &lhs, &rhs, -1)
                        && !rp_facts_has(facts, &fact)) {
                    rp_facts_add(facts, &fact);
                }
            }
        } else {
            ok = rp_constraint_add(facts, array, &rhs, &lhs, op == OP_LT)
                && (op != OP_EQ || rp_constraint_add(facts, array, &lhs, &rhs, false));
        }
    }
    if (ok && !array) {
        ok = rp_constraints_consistent(facts, NULL);
        for (int i = 0; i < facts->n && ok; i++) {
            const RpFact* fact = rp_fact_at(facts, i);
            if (fact->kind == RP_NE && rp_ge(&fact->form, &(AffForm){0}, &bounds)
                    && rp_ge(&(AffForm){0}, &fact->form, &bounds)) {
                ok = false;
                break;
            }
        }
    }
    if (ok && array && !rp_constraints_consistent(facts, array)) {
        AffForm len = {0};
        AffAtom atom = rp_len_atom(array);
        aff_add_term(&len, &atom, 1);
        ok = !rp_constraint_ge(&len, &(AffForm){.c = 1}, &bounds);
        // An impossible predicate can still hold for an empty array.
        // Discard its element facts before they reach reads or iteration.
        if (ok) {
            for (int i = facts->n - 1; i >= 0; i--) {
                if (rp_fact_at(facts, i)->kind == RP_ELEMENT && rp_key_eq(&rp_fact_at(facts, i)->key, array)) {
                    rp_facts_remove_at(facts, i);
                }
            }
        }
    }
    if (!ok) {
        rp_facts_truncate(facts, before);
        if (!rp_solving_loop && !rp_certifying) {
            error_node(stmt, "入力制約が矛盾しています");
        }
    }
}

static bool rp_walk_stmt(Node* stmt, RpFacts* facts, RpCtx* ctxs) {
    if (facts->unreachable) {
        return false;
    }
    if (!stmt || stmt->constraint_debug) {
        return true;
    }
    rp_validate_write(stmt, facts, ctxs);
    switch (stmt->kind) {
    case ND_INPUT_CONSTRAINT:
        rp_input_constraint(stmt, facts);
        return true;
    case ND_BLOCK: {
        bool falls = rp_walk_stmts(stmt->body, facts, ctxs)
            && rp_walk_stmts(stmt->drop_frees, facts, ctxs);
        rp_mark_extreme(stmt);
        return falls;
    }
    case ND_IF: {
        RpFacts yes, no;
        rp_condition(stmt->cond, facts, ctxs, &yes, &no);
        bool falls_yes = rp_walk_stmt(stmt->then, &yes, ctxs);
        bool falls_no = rp_walk_stmt(stmt->els, &no, ctxs);
        rp_facts_dispose(facts);
        if (falls_yes && falls_no) {
            rp_flow_join(facts, &yes, &no);
        } else if (falls_yes) {
            *facts = yes;
            rp_facts_dispose(&no);
        } else {
            *facts = no;
            rp_facts_dispose(&yes);
        }
        return falls_yes || falls_no;
    }
    case ND_WHILE:
        rp_loop(stmt, facts, ctxs);
        return true;
    case ND_FOR:
        // 書き換え漏れ（プロトコル不成立で診断済みの形）。事実は
        // 保守的に全て落とす
        rp_walk_stmt(stmt->then, facts, ctxs);
        rp_walk_stmt(stmt->els, facts, ctxs);
        rp_facts_truncate(facts, 0);
        return true;
    case ND_RETURN: {
        RpEffects eff = { 0 };
        rp_scan_expr(stmt->left_child, &eff);
        rp_mark_expr(stmt->left_child, facts, ctxs, &eff);
        return false;
    }
    case ND_BREAK:
    case ND_CONTINUE:
        return false;
    case ND_ASSIGN: {
        RpEffects eff = { 0 };
        rp_scan_expr(stmt->right_child, &eff);
        Node* target = stmt->left_child;
        if (target && target->kind != ND_LVAR && target->kind != ND_GVAR) {
            rp_scan_expr(target, &eff);
        }
        rp_mark_assignment(stmt, facts, ctxs, &eff);
        Node* rhs = stmt->right_child;
        RpHyp hyp = {0};
        RpBounds bounds = {facts, &eff, NULL, &hyp};
        bool nonnegative = target && target->len > 0 && rhs && rhs->type
            && rhs->type->kind == TY_INT
            && (target->kind == ND_LVAR || target->kind == ND_GVAR)
            && rp_nonnegative_assignment(rhs, &bounds);

        if (rp_aliasable_slot(target) || rp_indirect_place(target)) {
            rp_facts_truncate(facts, 0);
            return true;
        }
        if (stmt->right_child && stmt->right_child->kind == ND_APPEND
                && target && (target->kind == ND_LVAR || target->kind == ND_GVAR)) {
            rp_transfer_append(stmt->right_child, facts);
            RpKey key = rp_key_of_node(target);
            rp_facts_drop_key(facts, &key);
            return true;
        }
        RpFacts before;
        if (rp_collection_count) {
            rp_facts_copy(&before, facts);
        }
        rp_scan_store(stmt->reresolve ? stmt->reresolve : target, &eff);
        rp_apply_effects(facts, &eff);
        if (target && (target->kind == ND_LVAR || target->kind == ND_GVAR)) {
            RpKey key = rp_key_of_node(target);
            RpEffects writes = eff;
            rp_touch(&writes, writes.vars, &writes.nvars, &key);
            rp_record_accesses(stmt->right_child, facts, &writes);
        } else if (stmt->opassign_hoisted) {
            rp_record_update(target, facts, &eff);
        } else {
            rp_record_accesses(stmt, facts, &eff);
        }
        Node* value = rp_unwrap_copy(stmt->right_child);
        if ((!eff.clear_all && !eff.drops_globals && !eff.nvars && !eff.nlens)
                || (value && !eff.clear_all && (rp_input_call(value)
                    || (value->comp_block && value->proof_comp_unfiltered)
                    || value->slice_prefix > 0))) {
            rp_transfer_assign(stmt, facts, &eff);
        } else {
            // 右辺の前後でどの値を読んだか保証できない。
            if (target && (target->kind == ND_LVAR || target->kind == ND_GVAR)) {
                RpKey key = rp_key_of_node(target);
                rp_facts_drop_key(facts, &key);
            }
        }
        if (nonnegative) {
            RpKey key = rp_key_of_node(target);
            AffForm var = {.n = 1, .atoms = {rp_var_atom(&key)}, .coeff = {1}};
            rp_assume_ge(facts, &var, &(AffForm){0}, false);
        }
        if (rp_collection_count) {
            rp_store_collection_value(stmt, &before, facts, &eff);
            rp_store_tuple_value(stmt, &before, facts, &eff);
            rp_facts_dispose(&before);
            rp_activate_collection(stmt, facts);
        }
        return true;
    }
    case ND_APPEND: {
        RpEffects eff = {0};
        rp_scan_expr(stmt, &eff);
        rp_mark_expr(stmt, facts, ctxs, &eff);
        rp_transfer_append(stmt, facts);
        rp_record_accesses(stmt->left_child, facts, &eff);
        return true;
    }
    default: {
        RpEffects eff = { 0 };
        rp_scan_expr(stmt, &eff);
        rp_mark_stmt_parts(stmt, facts, ctxs, &eff);
        rp_apply_effects(facts, &eff);
        rp_record_accesses(stmt, facts, &eff);
        return true;
    }
    }
}

// LSP の警告には、直線的な文列で確定した値と長さだけを使う。
// 分岐・ループを抜けた後や、副作用を絞れない式の後は事実を捨てる。
static bool bounds_var(Node* e) {
    return e && (e->kind == ND_LVAR || e->kind == ND_GVAR);
}

static bool bounds_fact(const RpFacts* facts, Node* var, int kind, long* out) {
    if (!bounds_var(var)) {
        return false;
    }
    RpKey key = rp_key_of_node(var);
    int pos = rp_facts_find(facts, &key, kind);
    if (pos < 0) {
        return false;
    }
    *out = rp_fact_at(facts, pos)->form.c;
    return true;
}

static bool bounds_value(Node* e, const RpFacts* facts, long* out) {
    if (!e || !e->type || e->type->kind != TY_INT) {
        return false;
    }
    return const_int_value(e, out) || bounds_fact(facts, e, 0, out)
        || (e->kind == ND_LEN && bounds_fact(facts, e->left_child, 1, out));
}

static bool bounds_length(Node* e, const RpFacts* facts, long* out) {
    if (!e || !e->type) {
        return false;
    }
    if (e->type->kind == TY_ARRAY) {
        return const_index_len(e, out) || bounds_fact(facts, e, 1, out);
    }
    if (is_str_type(e->type)) {
        if (e->lit_id > 0) {
            char* bytes;
            int len;
            str_lit_get(e->lit_id, &bytes, &len);
            *out = len;
            return true;
        }
        return bounds_fact(facts, e, 1, out);
    }
    return false;
}

static bool bounds_index_parts(Node* e, Node** base, Node** index) {
    if (!e) {
        return false;
    }
    *base = e->left_child;
    if (e->kind == ND_INDEX && *base && (*base)->type
            && (*base)->type->kind == TY_ARRAY) {
        *index = e->right_child;
    } else if (e->kind == ND_MCALL && *base && is_str_type((*base)->type)
            && e->func && e->func->from_prelude
            && e->len == 11 && !memcmp(e->name, "__getitem__", 11)) {
        *index = e->args;
    } else {
        return false;
    }
    return *index && (*index)->type && (*index)->type->kind == TY_INT;
}

// 許可する文は、添え字を必ず評価する単純な形だけ。ループ内では
// この文が本体の全体であることも確認する。
static bool bounds_scalar(Node* e) {
    return e && e->type && e->type->kind == TY_INT && (e->kind == ND_NUM || bounds_var(e));
}

static Node* bounds_access(Node* stmt) {
    Node* e = stmt;
    if (stmt->kind == ND_ASSIGN && bounds_var(stmt->left_child)) {
        e = stmt->right_child;
    } else if (stmt->kind == ND_FUNCALL && stmt->builtin == BUILTIN_PRINT_INT
            && stmt->args && !stmt->args->next) {
        e = stmt->args;
    } else if (stmt->kind == ND_FUNCALL && stmt->len == 9
            && !memcmp(stmt->name, "__println", 9) && stmt->args && !stmt->args->next) {
        Node* conversion = stmt->args;
        if (conversion->kind == ND_MCALL && conversion->len == 7
                && !memcmp(conversion->name, "__str__", 7) && conversion->func
                && conversion->left_child && is_str_type(conversion->left_child->type)
                && can_print_int_directly(conversion->func)) {
            e = conversion->left_child;
        }
    } else if (stmt->kind == ND_RETURN) {
        e = stmt->left_child;
    }
    // 整数の加減乗算は両辺を評価する。もう片方が副作用のない
    // 単純な値なら、添え字まで評価が到達する。
    while (e && e->kind == ND_BINOP && e->type && e->type->kind == TY_INT
            && (e->op.binop == OP_ADD || e->op.binop == OP_SUB || e->op.binop == OP_MUL)) {
        if (bounds_scalar(e->left_child)) {
            e = e->right_child;
        } else if (bounds_scalar(e->right_child)) {
            e = e->left_child;
        } else {
            break;
        }
    }
    return e;
}

static bool bounds_loop_index(Node* e, const RpKey* var, long iter, long* out) {
    Node* ref = e;
    long delta = 0;
    bool subtract = false;
    if (e->kind == ND_BINOP && (e->op.binop == OP_ADD || e->op.binop == OP_SUB)
            && const_int_value(e->right_child, &delta)) {
        ref = e->left_child;
        subtract = e->op.binop == OP_SUB;
    }
    if (!bounds_var(ref)) {
        return false;
    }
    RpKey key = rp_key_of_node(ref);
    if (!rp_key_eq(&key, var)) {
        return false;
    }
    return subtract ? !__builtin_sub_overflow(iter, delta, out)
                    : !__builtin_add_overflow(iter, delta, out);
}

static void bounds_warn_loop(Node* wrapper, Node* loop, const RpFacts* facts) {
    // 値域証明と同じ while のメタデータを使う。先頭文は反復変数を
    // 束縛する合成文。残りが添え字を必ず読む単文なら、break や
    // continue で境界の反復を飛ばすことはない。
    Node* user_body = loop->then->body->next;
    if (user_body && user_body->kind == ND_BLOCK && !user_body->next) {
        user_body = user_body->body;
    }
    if (!user_body || user_body->next || user_body->kind == ND_RETURN) {
        return;
    }
    Node* access = bounds_access(user_body);
    Node* base;
    Node* index;
    long len;
    if (!bounds_index_parts(access, &base, &index)
            || !bounds_var(base) || !bounds_length(base, facts, &len)) {
        return;
    }
    RpKey var = {loop->rl_var_global, loop->rl_var_off,
                 loop->rl_var_name, loop->rl_var_nlen};
    RpKey base_key = rp_key_of_node(base);
    if (rp_key_eq(&base_key, &var)) {
        return;
    }
    if (user_body->kind == ND_ASSIGN) {
        Node* dest = user_body->left_child;
        RpKey target = rp_key_of_node(dest);
        if ((!target.global && dest->offset <= rp_param_bytes)
                || rp_key_eq(&target, &base_key) || rp_keyset_has(&rp_escaped, &target)) {
            return;
        }
    }

    Node* init = wrapper->init;
    long first = 0;
    long last;
    if (loop->rl_counter) {
        if (!bounds_value(init, facts, &last) || last <= 0) {
            return;
        }
        last--;
    } else {
        while (init && (init->kind == ND_MCALL || init->kind == ND_MEMBER)
                && init->func && init->func->from_prelude
                && init->func->len == 3 && !memcmp(init->func->name, "rev", 3)
                && !init->args) {
            init = init->left_child;
        }
        if (!init || !init->args || !init->args->next) {
            return;
        }
        Node* lo = init->args;
        Node* hi = lo->next;
        if (!init->func || !init->func->from_prelude
                || !bounds_value(lo, facts, &first) || !bounds_value(hi, facts, &last)) {
            return;
        }
        if (!loop->rl_incl) {
            if (first >= last) {
                return;
            }
            last--;
        } else if (first > last) {
            return;
        }
    }
    // i +/- 定数が両端でオーバーフローしなければ区間内でもしない。
    // どちらかの端が許可範囲外なら、そこで使われる具体値を報告する。
    long first_index, last_index;
    if (bounds_loop_index(index, &var, first, &first_index)
            && bounds_loop_index(index, &var, last, &last_index)) {
        if (index_outside(first_index, len)) {
            warn_index(access, index, first_index, len, &first);
        } else if (index_outside(last_index, len)) {
            warn_index(access, index, last_index, len, &last);
        }
    }
}

// リテラル同士の隣接した束縛を追えるよう、明らかに副作用のない
// 初期化式だけは、それまでの事実を引き継ぐ。
static bool bounds_quiet(Node* e, const RpFacts* facts) {
    long value;
    if (bounds_value(e, facts, &value) || bounds_var(e)) {
        return true;
    }
    if (e->lit_id > 0 && is_str_type(e->type) && e->func && e->func->from_prelude) {
        return true;
    }
    if (e->kind == ND_NEWARRAY) {
        return bounds_quiet(e->left_child, facts) && bounds_quiet(e->right_child, facts);
    }
    if (e->kind != ND_ARRAY) {
        return false;
    }
    for (Node* item = e->body; item; item = item->next) {
        if (!bounds_quiet(item, facts)) {
            return false;
        }
    }
    return true;
}

static void bounds_warn_chain(Node* chain, RpFacts* facts) {
    for (Node* stmt = chain; stmt; stmt = stmt->next) {
        if (stmt->kind == ND_BLOCK && !stmt->init) {
            bounds_warn_chain(stmt->body, facts);
            continue;
        }
        if (stmt->kind == ND_BLOCK && stmt->init) {
            for (Node* part = stmt->body; part; part = part->next) {
                if (part->kind == ND_WHILE && part->rl_proof && part->tok == stmt->tok) {
                    bounds_warn_loop(stmt, part, facts);
                    break;
                }
            }
        }
        Node* access = bounds_access(stmt);
        Node* base;
        Node* index;
        long len, value;
        if (bounds_index_parts(access, &base, &index)
                && bounds_length(base, facts, &len)
                && bounds_value(index, facts, &value) && index_outside(value, len)) {
            warn_index(access, index, value, len, NULL);
        }

        if (stmt->kind != ND_ASSIGN || !bounds_var(stmt->left_child)) {
            rp_facts_truncate(facts, 0);
            continue;
        }
        RpKey key = rp_key_of_node(stmt->left_child);
        if ((!key.global && key.off <= rp_param_bytes) || rp_keyset_has(&rp_escaped, &key)) {
            rp_facts_truncate(facts, 0);
            continue;
        }
        Node* rhs = stmt->right_child;
        while (rhs && rhs->kind == ND_COPY) {
            rhs = rhs->left_child;
        }
        if (!rhs || !bounds_quiet(rhs, facts)) {
            rp_facts_truncate(facts, 0);
        }
        int kind = 0;
        bool known = bounds_value(rhs, facts, &value);
        if (!known) {
            kind = 1;
            known = bounds_length(rhs, facts, &value);
        }
        rp_facts_drop_key(facts, &key);
        if (known) {
            AffForm form;
            aff_const(&form, value);
            rp_facts_set(facts, &key, kind, &form, false);
        }
    }
}

static void bounds_warn_statements(Node* chain) {
    RpFacts facts;
    rp_facts_init(&facts);
    bounds_warn_chain(chain, &facts);
    rp_facts_dispose(&facts);
}

static bool rp_zero_constructor(Node* rhs, const char* lang, int arity) {
    if (!rhs || rhs->kind != ND_FUNCALL || !rp_named_method(rhs, "__init__")
            || !rhs->func->klass || !rhs->args || rhs->args->next
            || rhs->args->kind != ND_FUNCREF || !rp_named_method(rhs->args, "zero_int")
            || rhs->args->func->klass) {
        return false;
    }
    Class* klass = rhs->func->klass;
    if (!class_has_lang(klass, lang)
            || klass->targ_count != arity) {
        return false;
    }
    for (int i = 0; i < arity; i++) {
        if (klass->targs[i]->kind != TY_INT) {
            return false;
        }
    }
    return true;
}

static bool rp_empty_rows(Node* rhs) {
    if (!rhs || !rhs->type || rhs->type->kind != TY_ARRAY
            || rhs->type->elem->kind != TY_ARRAY) {
        return false;
    }
    Node* fill = rhs->left_child;
    if (rhs->kind == ND_MCALL && rp_named_method(rhs, "__mul__")
            && fill && fill->kind == ND_ARRAY && fill->array_len == 1) {
        fill = fill->body;
    } else if (rhs->kind != ND_NEWARRAY) {
        return false;
    }
    return fill && fill->kind == ND_ARRAY && fill->array_len == 0;
}

// An empty literal can still have an unresolved element type. The typed
// append arguments are checked during certification.
static bool rp_empty_tuple_array(Node* rhs, const Type* type) {
    return rhs && rhs->kind == ND_ARRAY && rhs->array_len == 0 && !rhs->body
        && type && type->kind == TY_ARRAY
        && (type->elem->kind == TY_TUPLE || type->elem->kind == TY_UNKNOWN);
}

typedef struct {
    Node* inits[RP_COLLECTION_LIMIT];
    int ninits;
    RpKey enum_sources[RP_COLLECTION_LIMIT];
    int nsources;
    RpKey arrays[RP_COLLECTION_LIMIT];
    int narrays;
    AffForm counts[RP_COLLECTION_LIMIT];
    int ncounts;
} RpCollectionInputs;

static void rp_find_collection_inputs(Node* chain, RpCollectionInputs* inputs) {
    for (Node* n = chain; n; n = n->next) {
        if (n->kind == ND_ASSIGN && rp_slot(n->left_child)) {
            Node* target = n->left_child;
            if (target->type && target->type->kind == TY_ARRAY
                    && target->type->elem->kind == TY_INT && inputs->narrays < RP_COLLECTION_LIMIT) {
                RpKey key = rp_key_of_node(target);
                int j = 0;
                while (j < inputs->narrays && !rp_key_eq(&key, &inputs->arrays[j])) {
                    j++;
                }
                if (j == inputs->narrays) {
                    inputs->arrays[inputs->narrays++] = key;
                }
            }
            Node* rhs = rp_unwrap_copy(n->right_child);
            AffForm count;
            bool clamped;
            if (target->type && target->type->kind == TY_ARRAY && target->type->elem->kind == TY_INT
                    && inputs->ncounts < RP_COLLECTION_LIMIT
                    && rp_len_form_of_rhs(rhs, &count, &clamped)
                    && (count.n == 0 || (count.n == 1 && count.c == 0
                        && count.atoms[0].kind == AFF_VAR && count.coeff[0] == 1))) {
                int i = 0;
                while (i < inputs->ncounts && !aff_eq(&inputs->counts[i], &count)) {
                    i++;
                }
                if (i == inputs->ncounts) {
                    inputs->counts[inputs->ncounts++] = count;
                }
            }
            if (inputs->ninits < RP_COLLECTION_LIMIT
                    && (rp_empty_rows(rhs) || rp_empty_tuple_array(rhs, n->left_child->type) || rp_zero_constructor(rhs, "deque", 1)
                        || rp_zero_constructor(rhs, "dict", 2))) {
                inputs->inits[inputs->ninits++] = n;
            }
        } else if (n->kind == ND_BLOCK) {
            rp_find_collection_inputs(n->body, inputs);
        } else if (n->kind == ND_IF || n->kind == ND_WHILE) {
            if (n->proof_enum_counter && n->proof_array_source && inputs->nsources < RP_COLLECTION_LIMIT) {
                inputs->enum_sources[inputs->nsources++] = rp_key_of_node(n->proof_array_source);
            }
            rp_find_collection_inputs(n->then, inputs);
            rp_find_collection_inputs(n->els, inputs);
        }
    }
}

// Check the candidate inductively. The fresh constructor establishes it
// (empty rows/queue or a dictionary whose missing value is zero), and all
// reachable writes must preserve it. During this walk, facts can be used to
// verify later writes, but access flags and warnings are produced only in
// the final walk, once every write has been accounted for.
static bool rp_certify_collection(Node* init, RpCollectionKind kind, const RpKey* bound,
                                  bool nonnegative, const AffForm* count) {
    if (rp_collection_count == RP_COLLECTION_LIMIT) {
        return false;
    }
    RpCollection c = {.init = init, .key = rp_key_of_node(init->left_child),
        .kind = kind, .nonnegative = nonnegative, .valid = true};
    if (count) {
        c.length = *count;
        c.components = UINT_MAX;
    } else {
        AffAtom len = rp_len_atom(bound);
        aff_add_term(&c.length, &len, 1);
    }
    int param = !bound || bound->global ? -1 : layout_param_index(bound->off);
    if ((param >= 0 && param < rp_function->nparams)
            || (bound && rp_keyset_has(&rp_escaped, bound))
            || rp_aliasable_slot(init->left_child) || rp_keyset_has(&rp_escaped, &c.key)
            || (c.key.global && rp_call_may_write_global(&c.key))
            || !rp_collection_uses(&c, rp_function->body, NULL, NULL, true)
            || c.nwrites == 0) {
        free(c.writes);
        return false;
    }
    RpCollection* slot = &rp_collections[rp_collection_count++];
    *slot = c;
    rp_certifying = slot;
    RpFacts facts;
    rp_facts_init(&facts);
    rp_walk_stmts(rp_function->body, &facts, NULL);
    rp_facts_dispose(&facts);
    rp_certifying = NULL;
    free(slot->writes);
    slot->writes = NULL;
    if (!slot->valid || slot->seen != slot->nwrites) {
        rp_collection_count--;
        return false;
    }
    return true;
}

static void rp_certify_collections(void) {
    RpCollectionInputs inputs = {0};
    rp_find_collection_inputs(rp_function->body, &inputs);
    for (int i = 0; i < inputs.ninits; i++) {
        Node* init = inputs.inits[i];
        if (rp_empty_rows(rp_unwrap_copy(init->right_child))) {
            RpKey key = rp_key_of_node(init->left_child);
            if (!rp_certify_collection(init, RP_ROWS, &key, true, NULL)) {
                rp_certify_collection(init, RP_ROWS, &key, false, NULL);
            }
        }
    }
    int graphs = rp_collection_count;
    for (int i = 0; i < inputs.ninits; i++) {
        Node* init = inputs.inits[i];
        Node* rhs = rp_unwrap_copy(init->right_child);
        if (rp_empty_tuple_array(rhs, init->left_child->type)) {
            for (int j = 0; j < inputs.ncounts; j++) {
                if (rp_certify_collection(init, RP_TUPLES, NULL, true, &inputs.counts[j])) {
                    break;
                }
            }
        } else if (rp_zero_constructor(rhs, "dict", 2)) {
            for (int j = 0; j < inputs.nsources; j++) {
                if (rp_certify_collection(init, RP_DICT, &inputs.enum_sources[j], true, NULL)) {
                    break;
                }
            }
        } else if (rp_zero_constructor(rhs, "deque", 1)) {
            bool proved = false;
            for (int j = 0; j < graphs && !proved; j++) {
                RpCollection* graph = &rp_collections[j];
                proved = rp_certify_collection(init, RP_QUEUE, &graph->key, graph->nonnegative, NULL);
            }
            for (int j = 0; j < inputs.narrays && !proved; j++) {
                proved = rp_certify_collection(init, RP_QUEUE, &inputs.arrays[j], true, NULL)
                    || rp_certify_collection(init, RP_QUEUE, &inputs.arrays[j], false, NULL);
            }
        }
    }
}

// 値域証明の入口: 検査済みの関数ごとに本体を歩く。本体検査が
// 全て終わった後（drop_analysis の直前）にだけ呼ぶ
void range_proof_analysis(Function* prog) {
    rp_only_zero_int_factory = true;
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn->from_prelude && !rp_zero_int_refs(fn->body)) {
            rp_only_zero_int_factory = false;
            break;
        }
    }
    // An entry-point global that no other checked function can name and
    // whose address never escapes cannot be rebound by a callback. Disable
    // this exception entirely if the entry point can be called from Spell.
    rp_main_addressable = false;
    bool main_seen = false;
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn_body_checked(fn)) {
            bool entry = rp_is_main(fn);
            rp_main_addressable |= entry && main_seen;
            main_seen |= entry;
            rp_scan_references(fn->body, entry, false);
        }
    }
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn_body_checked(fn)) {
            continue;
        }
        // この関数の中でアドレスを取られた変数を先に集める
        rp_escaped.n = 0;
        rp_wrapped_count = rp_read_count = 0;
        rp_function = fn;
        rp_in_main = rp_is_main(fn);
        rp_param_bytes = layout_param_area_bytes(fn->nparams);
        rp_scan_references(fn->body, rp_in_main, true);
        rp_collection_count = 0;
        if (!fn->from_prelude && !error_diag_count) {
            rp_certify_collections();
            rp_reset_mentions();
        }
        if (error_diag_count == 0 && !fn->from_prelude) {
            bounds_warn_statements(fn->body);
            rp_reset_mentions();
        }
        RpFacts facts;
        rp_facts_init(&facts);
        rp_walk_stmts(fn->body, &facts, NULL);
        rp_facts_dispose(&facts);
        rp_reset_mentions();
    }
    free(rp_other_globals.v);
    rp_other_globals = (RpKeySet){0};
    free(rp_reads);
    rp_reads = NULL;
    rp_read_count = rp_read_cap = 0;
    free(rp_wrapped_forms);
    rp_wrapped_forms = NULL;
    rp_wrapped_count = rp_wrapped_cap = 0;
    free(rp_escaped.v);
    rp_escaped.v = NULL;
    rp_escaped.n = 0;
    rp_escaped.cap = 0;
}
