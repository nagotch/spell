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

void warn_index(Node* access, Node* index, long value, long len,
                       const long* iteration) {
    Token* bracket = access->tok;
    Token* tok = index->tok;
    if (!tok_in_src(bracket) || bracket->len != 1 || bracket->str[0] != '['
            || !tok_in_src(tok) || tok->len <= 0) {
        return;
    }
    long start = (long)((uintptr_t)tok->str - (uintptr_t)src);
    if (iteration) {
        warning_at(start, start + tok->len,
            "ループ変数が%ldのとき、添え字%ldは長さ%ldの範囲外です", *iteration, value, len);
    } else {
        warning_at(start, start + tok->len, "添え字%ldは長さ%ldの範囲外です", value, len);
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
bool aff_form_of_expr(Node* e, AffForm* out) {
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
            if (is_extern_name(e->name, e->len)) {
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
    case ND_EXCHANGE_SLOTS: {
        Node* slots[] = {e->left_child, e->right_child};
        for (int i = 0; i < 2; i++) {
            RpKey k = rp_key_of_node(slots[i]);
            rp_touch(eff->vars, &eff->nvars, &k);
            rp_touch(eff->lens, &eff->nlens, &k);
        }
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
    case ND_EXCHANGE_SLOTS: {
        Node* slots[] = {e->left_child, e->right_child};
        for (int i = 0; i < 2; i++) {
            RpKey k = rp_key_of_node(slots[i]);
            rp_keyset_add(&st->written, &k);
            rp_keyset_add(&st->lenchanged, &k);
        }
        break;
    }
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
        if (all_disjoint && !error_capture_enabled()) {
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
    *out = facts->v[pos].form.c;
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
        if (dest->kind != ND_LVAR || dest->offset <= rp_param_bytes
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
        Node* lo = init->args;
        Node* hi = lo->next;
        if (!init->func || !init->func->from_prelude
                || !bounds_value(lo, facts, &first) || !bounds_value(hi, facts, &last)) {
            return;
        }
        if (!loop->rl_incl) {
            if (first == last) {
                return;
            }
            if (first < last) {
                last--;
            } else {
                first--;
            }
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

static void bounds_warn_statements(Node* chain) {
    RpFacts facts;
    rp_facts_init(&facts);
    for (Node* stmt = chain; stmt; stmt = stmt->next) {
        if (stmt->kind == ND_BLOCK && stmt->init) {
            for (Node* part = stmt->body; part; part = part->next) {
                if (part->kind == ND_WHILE && part->rl_proof && part->tok == stmt->tok) {
                    bounds_warn_loop(stmt, part, &facts);
                    break;
                }
            }
        }
        Node* access = bounds_access(stmt);
        Node* base;
        Node* index;
        long len, value;
        if (bounds_index_parts(access, &base, &index)
                && bounds_length(base, &facts, &len)
                && const_int_value(index, &value) && index_outside(value, len)) {
            warn_index(access, index, value, len, NULL);
        }

        if (stmt->kind != ND_ASSIGN || !bounds_var(stmt->left_child)) {
            facts.n = 0;
            continue;
        }
        RpKey key = rp_key_of_node(stmt->left_child);
        if ((!key.global && key.off <= rp_param_bytes) || rp_keyset_has(&rp_escaped, &key)) {
            facts.n = 0;
            continue;
        }
        Node* rhs = stmt->right_child;
        while (rhs && rhs->kind == ND_COPY) {
            rhs = rhs->left_child;
        }
        if (!rhs || !bounds_quiet(rhs, &facts)) {
            facts.n = 0;
        }
        int kind = 0;
        bool known = bounds_value(rhs, &facts, &value);
        if (!known) {
            kind = 1;
            known = bounds_length(rhs, &facts, &value);
        }
        rp_facts_drop_key(&facts, &key);
        if (known) {
            AffForm form;
            aff_const(&form, value);
            rp_facts_set(&facts, &key, kind, &form);
        }
    }
    rp_facts_dispose(&facts);
}

// 値域証明の入口: 検査済みの関数ごとに本体を歩く。本体検査が
// 全て終わった後（drop_analysis の直前）にだけ呼ぶ
void range_proof_analysis(Function* prog) {
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn_body_checked(fn)) {
            continue;
        }
        // この関数の中でアドレスを取られた変数を先に集める
        rp_escaped.n = 0;
        rp_param_bytes = layout_param_area_bytes(fn->nparams);
        rp_scan_escaped(fn->body);
        if (error_capture_enabled() && error_diag_count == 0 && !fn->from_prelude) {
            bounds_warn_statements(fn->body);
        }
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
