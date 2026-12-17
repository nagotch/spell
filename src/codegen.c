// コード生成: 型検査済みの AST から x86-64 アセンブリ（GAS 形式）を標準出力へ出す。
// 値の受け渡しは3通りある:
//   gen(node)       … 式の値を 1 つ push した状態で戻る（従来のスタックマシン方式）
//   gen_rax(node)   … 式の値を rax に入れて戻る（スタック増減なし）
//   gen_discard(node) … 文として評価し、値は捨てる（スタック増減なし。評価自体は省略しない）
// 移行済みのノード種別では gen は gen_rax + push として定義され、
// gen_rax のフォールバックは未移行の種別に対してだけ gen + pop を使う（片方向）。
#include "spell.h"
#include <limits.h>

static void gen(Node* node);
static void gen_rax(Node* node);
static void gen_rax_tindex(Node* node);
static void gen_discard(Node* node);
static void gen_push(Node* node);
static void gen_rax_num(Node* node);
static void gen_rax_assign(Node* node);
static void emit_free_array_call(int depth);
static void emit_copy_tuple_call(Type* t, int category);
static void emit_free_tuple_call(Type* t);
static void emit_free_value_call(Type* t, int depth);
static void emit_copy_array_typed_call(Type* t);
bool type_strict_equals(Type* a, Type* b);
static int cg_used_copy_array;
static void emit_gen_clear(Node* node);
static bool fits_imm32(long val);
static void emit_divmod_adjust(bool is_mod);
static const char* comparison_cc(BinOp op, bool when_true);
static void gen_binop(Node* node, bool flags_only);
// 定数畳み込み（expr.c。parse_internal.h で宣言されている）
bool const_int_value(Node* node, long* out);
static Function* find_plain_function(char* name, int len);
static void print_global_ref(int len, char* name);
static Function* cg_functions;
static bool* cg_used_str_lits;
static Field* cg_char_compare_field;
static Class* cg_str_class;

static int max_label = 0;

// 新しいラベル番号を1つ取る
static int new_label() {
    return max_label++;
}
// 生成中のループの積み重ね（step 137 でスタック化）。break /
// continue は深さに応じて N 番目の要素を対象にする。各要素は
// ループへ入った時点のラベルとスコープ深さを持つ
typedef struct CgLoop CgLoop;
struct CgLoop {
    int label;
    int scope_depth;
    Node* invariant_mod;
    int invariant_offset;
    CgLoop* next;
};
static CgLoop* cg_loops = NULL;

// ND_BREAK / ND_CONTINUE の深さ（step 137）。0（未設定）は1として読む
static int node_exit_depth(Node* node) {
    return node->exit_depth > 0 ? node->exit_depth : 1;
}

// 深さ depth のループ（1 = 最も内側）をスタックから引く
static CgLoop* cg_loop_at(int depth) {
    CgLoop* lp = cg_loops;
    for (int i = 1; i < depth && lp; i++) {
        lp = lp->next;
    }
    return lp;
}

// 生成中の関数がラムダの場合、その環境ポインタ退避スロットのオフセット。
// ラムダでなければ 0（捕捉変数や環境経由の捕捉は現れない）
static int current_env_offset = 0;

// 生成中の関数（step 101）。return の終了時ドロップが、その関数の
// ドロップ対象スロットを引くために使う
static Function* cg_current_fn = NULL;

// 借用引数（step 106）: ノードが「生成中の関数の rw 引数の読み取り」
// なら true。rw 引数のスロットには呼び出し側のスロットのアドレスが
// 入っているため、変数そのものへの読み書きは二重間接になる
static bool lvar_is_rw_param(Node* n) {
    if (!n || n->kind != ND_LVAR || !cg_current_fn) {
        return false;
    }
    int idx = layout_param_index(n->offset);
    return idx >= 0 && idx < cg_current_fn->nparams && idx < 6
        && cg_current_fn->param_borrow[idx] == BORROW_RW;
}

// ---- スタック深度カウンタと rsp を触る命令の出力（step 128） ----
//
// gen 系で rsp を変更する命令（push / pop / sub rsp / add rsp と、
// エピローグの mov rsp, rbp）は全てこのヘルパ群経由で出す。
// stack_depth は、生成中の関数の入口（呼び出し側が戻りアドレスを
// 積んだ時点で 1）からのスタック深度を 8 バイト単位で数える。
// 関数入口の rsp は 16 バイト境界から 8 ずれている（mod 16 で 8）
// ため、stack_depth が偶数の地点では rsp が 16 バイト境界にそろう。
// step 129 の静的パリティ化（呼び出し時の整列をコンパイル時に
// 決める）がこの値を参照する。このステップではカウンタは出力に
// 一切影響しない（出すテキストは従来の printf と同一）。
// 手書きランタイム（emit_rt_*）は自前で整列を管理するため対象外で、
// このヘルパ群を使わない。カウンタの種は codegen() が関数の
// プロローグを出す直前に 1 へ戻す。return のエピローグは戻り経路
// の深さにカウンタを動かすため、gen_rax_return が生成の継続に
// 備えて入口の深さを保存・復元する。
static int stack_depth = 0;

static void emit_push(const char* reg) {
    printf("push %s\n", reg);
    stack_depth++;
}

static void emit_pop(const char* reg) {
    printf("pop %s\n", reg);
    stack_depth--;
}

static void emit_push_imm(long val) {
    printf("push %ld\n", val);
    stack_depth++;
}

static void emit_sub_rsp(int n) {
    // 深度は8バイト単位で数えるため、8の倍数でない量は静かに
    // ずれる。呼び出し側の不変条件として内部エラーで止める
    if (n % 8 != 0) {
        error_plain("内部エラー: sub rsp の量が8の倍数ではありません（%d）", n);
    }
    printf("sub rsp, %d\n", n);
    stack_depth += layout_stack_words(n);
}

static void emit_add_rsp(int n) {
    if (n % 8 != 0) {
        error_plain("内部エラー: add rsp の量が8の倍数ではありません（%d）", n);
    }
    printf("add rsp, %d\n", n);
    stack_depth -= layout_stack_words(n);
}

// エピローグの mov rsp, rbp: フレームと一時 push が全て巻き戻り、
// 深度は「戻りアドレス + 退避した rbp」の 2 に戻る
static void emit_mov_rsp_rbp(void) {
    printf("mov rsp, rbp\n");
    stack_depth = 2;
}

// ---- 呼び出し整列の静的パリティ化（step 129） ----
//
// 呼び出し地点の rsp のパリティは、gen_rax / gen_discard がどの
// 実行経路でもスタック増減ゼロという不変条件のおかげで、コンパ
// イル時に stack_depth から決まる（step 128 の簿記）。そのため
// 従来の実行時検査ダンス（mov rax, rsp / and rax, 15 / jnz で
// 分岐し、ずれていれば sub/add で寄せる12行）は不要になり:
//   - stack_depth が偶数の地点: rsp は16バイト境界にそろって
//     いるため、call だけを出す
//   - 奇数の地点: sub rsp, 8 / call / add rsp, 8 の3行だけを出す
// フレーム（プロローグの sub rsp）は codegen() 側で16バイト単位
// に切り上げてあるため、文位置（一時 push が無い地点）の呼び出し
// は常に対象の偶数側に寄る。
//
// AL（mov rax, 0）は可変長引数の被呼び出しのためだけに必要で、
// 生成コードから呼ばれる先に可変長関数は存在しない（spell の
// 関数・メソッド・__rt_spell_* ヘルパと、malloc / calloc / free /
// putchar / getchar は全て非可変長）。そのため、解決済みの関数と
// 既知の非可変長名では省略し、未解決の外部名（利用者が呼ぶ
// printf 等）でのみ保守的に残す。
//
// 検証用のアサートモード: 環境変数 SPELL_ASSERT_CALL_ALIGN が
// あると、各 call の直前に「rsp が16バイト境界にそろっている
// こと」の実行時検査（ずれていれば __rt_spell_align_error へ
// 飛ぶ）を残す。stack_depth の数え漏れはスタック破壊に直結する
// ため、スイートとコーパスはこのモードでも通してから確定する。
static int cg_used_align_error;

static bool call_align_assert(void) {
    static int cached = -1;
    if (cached < 0) {
        cached = getenv("SPELL_ASSERT_CALL_ALIGN") ? 1 : 0;
    }
    return cached != 0;
}

// ---- タプルレコード確保の箇所別カウンタ（step 161） ----
//
// コンパイル時に環境変数 SPELL_COUNT_TUPLE_ALLOCS がある場合だけ、
// 生成コードへ確保回数の計数と終了時レポート（stderr）を入れる。
// step 1（小型スカラタプルのインライン化）の効果測定用で、無効時は
// カウンタ用の命令・データ・登録コードを一切出さないため、生成
// アセンブリは従来とバイト同一になる。分類は「どの意味の確保か」で、
// ND_TCOPY の独立コピー、引数束縛、fill、捕捉、入れ子成分、配列要素
// の複製を分ける。コピーヘルパは NULL（未初期化タプル）では確保
// しないため、計数はヘルパ内の確保地点で行う

static bool tuple_alloc_count_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        cached = getenv("SPELL_COUNT_TUPLE_ALLOCS") ? 1 : 0;
    }
    return cached != 0;
}

static void emit_tuple_alloc_count(int category) {
    if (!tuple_alloc_count_enabled()) {
        return;
    }
    printf("inc qword ptr [rip + __spell_tuple_alloc_counts + %d]\n",
        category * layout_word_bytes());
}

static void emit_tuple_copy_category(int category) {
    if (!tuple_alloc_count_enabled()) {
        return;
    }
    printf("mov qword ptr [rip + __spell_tuple_alloc_category], %d\n", category);
}

// step 162 / step 173: インライン対象タプルの式は成分ワード領域のアドレスを返す
static bool cg_tuple_eligible(Type* t) { return type_inline_eligible(t); }
static Type* cg_call_ret_type(Node* e) {
    if (!e) return NULL;
    if (e->kind == ND_VCALL) {
        Type* lt = e->left_child ? e->left_child->type : NULL;
        if (lt && lt->kind == TY_FUNC) return lt->func_ret;
        return NULL;
    }
    if (e->kind == ND_FUNCALL && (e->klass || e->builtin || e->lit_id > 0)) {
        return NULL;
    }
    if (e->func) return e->func->return_type;
    return NULL;
}
static bool cg_owned_box(Node* e) {
    if (!e) return false;
    if (e->kind == ND_TBOX) return true;
    // 一時領域を持たない合成リテラル/コピー/呼び出しは箱詰めで生成される
    if ((e->kind == ND_TUPLE || e->kind == ND_TCOPY) && cg_tuple_eligible(e->type) && !e->temp_offset) return true;
    if ((e->kind == ND_FUNCALL || e->kind == ND_MCALL || e->kind == ND_VCALL
            || (e->kind == ND_MEMBER && e->func))
            && cg_tuple_eligible(cg_call_ret_type(e)) && !e->temp_offset) return true;
    if ((e->kind == ND_FUNCALL || e->kind == ND_MCALL
            || (e->kind == ND_MEMBER && e->func))
            && e->func && e->func->ret_boundary_box) return true;
    return false;
}
static InlineLocal* cg_inline_local(int offset) {
    if (!cg_current_fn) return NULL;
    for (InlineLocal* il = cg_current_fn->inline_locals; il; il = il->next)
        if (il->slot_offset == offset) return il;
    return NULL;
}
static bool cg_local_is_param(int offset) {
    if (!cg_current_fn) return false;
    int idx = layout_param_index(offset);
    return idx >= 0 && idx < cg_current_fn->nparams;
}
static bool cg_gvar_inline(Node* node) {
    return node->kind == ND_GVAR && global_tuple_inline(node);
}

static Capture* cg_cap_for_offset(int offset) {
    for (Capture* c = cg_current_fn->captures; c; c = c->next) {
        if (c->env_offset == offset) {
            return c;
        }
    }
    return NULL;
}

// dst <- src の成分ワード複写。tmp は dst/src と異なるレジスタ
static void emit_copy_tuple_words(const char* dst, const char* src, int count, const char* tmp) {
    for (int i = 0; i < count; i++) {
        printf("mov %s, [%s + %d]\n", tmp, src, i * layout_word_bytes());
        printf("mov [%s + %d], %s\n", dst, i * layout_word_bytes(), tmp);
    }
}

// 名前で呼ぶ先が AL=0 を要するかどうか。要しないのは自前の
// ランタイムヘルパと既知の非可変長 libc だけで、それ以外の
// 未解決の外部名は可変長かもしれないため残す
static bool call_name_needs_al(int len, const char* name) {
    if (len >= 11 && !memcmp(name, "__rt_spell_", 11)) {
        return false;
    }
    if (len == 6 && (!memcmp(name, "malloc", 6) || !memcmp(name, "calloc", 6))) {
        return false;
    }
    if (len == 6 && (!memcmp(name, "memcmp", 6) || !memcmp(name, "memchr", 6)
            || !memcmp(name, "memmem", 6) || !memcmp(name, "fwrite", 6))) {
        return false;
    }
    if (len == 4 && (!memcmp(name, "free", 4) || !memcmp(name, "puts", 4))) {
        return false;
    }
    if (len == 7 && (!memcmp(name, "putchar", 7) || !memcmp(name, "getchar", 7))) {
        return false;
    }
    return true;
}

// 呼び出しの前処理: 奇数深度なら sub rsp, 8 で寄せ、必要なら
// アサート検査と mov rax, 0 を出す。戻り値は「調整したか」で、
// emit_call_post が対の add rsp, 8 を出すために使う
static bool emit_call_pre(bool need_al) {
    bool adjusted = stack_depth % 2 != 0;
    if (adjusted) {
        emit_sub_rsp(8);
    }
    if (call_align_assert()) {
        // rax は呼び出し地点では死んでいる（従来のダンスも rax を
        // 壊していた）ため、検査に使ってよい
        printf("mov rax, rsp\n");
        printf("and rax, 15\n");
        printf("jnz __rt_spell_align_error\n");
        cg_used_align_error = 1;
    }
    if (need_al) {
        printf("mov rax, 0\n");
    }
    return adjusted;
}

static void emit_call_post(bool adjusted) {
    if (adjusted) {
        emit_add_rsp(8);
    }
}

// ---- 軽量レジスタ割り当て（step 111） ----
//
// 関数単位で、ループの中で熱い局所変数を最大5個まで callee-saved
// レジスタ（rbx, r12, r13, r14, r15）に固定する。割り当てた変数の
// 読み書きはスタックスロットではなくレジスタに対して生成し、
// 使用レジスタはフレーム末尾の退避スロットへプロローグで保存して
// 全ての復帰経路（return・末尾落ち）で復元する。callee-saved は
// 呼び出しをまたいで保たれることが ABI で保証されるため、関数
// 呼び出しを含むループでも変数を置きっぱなしにできる。生成コード
// 側で callee-saved を使う箇所（gen_append、gen_newarray_fresh）と
// ランタイムヘルパ（__rt_spell_*）は全て退避・復元済みであること
// を監査済み（step 111）。
//
// 健全性は変数単位の白リスト方式で担保する: 変数の全出現を走査し、
// 次のいずれかに当たればその変数は丸ごと対象外（スタックのまま）:
//   - 型が int / 配列に統一できない（出現ごとに種別が違う・型なし）
//   - アドレスを取られる（`&x`、rw 引数へ渡すための borrow_addr 包み）
//   - append の対象になる（スロットアドレス経由で書き戻すため）
//   - ラムダに捕捉される（捕捉の読み取りはスロットを直接読むため）
//   - 借用引数である（スロットの中身の意味が通常と違うため）
// スロットへ直接触る生成は、残り全て（読み取り・単純代入・ドロップ
// の読みと 0 化・ムーブ元の 0 化・引数の葉読み・二項演算のオペランド）
// を本節のヘルパ経由に寄せてある。アドレス生成（gen_addr）に割り当て
// 済み変数が到達したら内部エラーにする（白リストの漏れ検出）

static char* cg_alloc_reg_names[] = { "rbx", "r12", "r13", "r14", "r15" };

typedef struct CgRegVar CgRegVar;
struct CgRegVar {
    int offset;      // 変数のフレームスロットオフセット（ローカルのみ）
    int reg;         // cg_alloc_reg_names の添字
    int save_offset; // レジスタ退避先のフレームスロットオフセット
    // グローバルの昇格（step 113）: 昇格したグローバルなら名前。
    // NULL は通常のローカル。offset は使わない（-1 を入れる）
    char* gname;
    int glen;
};
static CgRegVar cg_regvars[5];
static int cg_nregvars = 0;

// オフセットがレジスタ割り当て済みならレジスタ名、なければ NULL
static const char* reg_name_for_offset(int offset) {
    for (int i = 0; i < cg_nregvars; i++) {
        if (!cg_regvars[i].gname && cg_regvars[i].offset == offset) {
            return cg_alloc_reg_names[cg_regvars[i].reg];
        }
    }
    return NULL;
}

// 名前がレジスタへ昇格したグローバルならレジスタ名、なければ NULL
// （step 113）。昇格は関数単位なので、現在の関数の割り当てだけを見る
static const char* reg_name_for_global(int len, char* name) {
    for (int i = 0; i < cg_nregvars; i++) {
        if (cg_regvars[i].gname && cg_regvars[i].glen == len
                && !memcmp(cg_regvars[i].gname, name, len)) {
            return cg_alloc_reg_names[cg_regvars[i].reg];
        }
    }
    return NULL;
}

// 変数の現在の値を reg へ読む命令を出す（割り当て済みならレジスタから）
static void emit_mov_reg_from_var(const char* reg, int offset) {
    const char* r = reg_name_for_offset(offset);
    if (r) {
        printf("mov %s, %s\n", reg, r);
    } else {
        printf("mov %s, [rbp-%d]\n", reg, offset);
    }
}

// reg の値を変数へ書く命令を出す（割り当て済みならレジスタへ）
static void emit_mov_var_from_reg(int offset, const char* reg) {
    const char* r = reg_name_for_offset(offset);
    if (r) {
        printf("mov %s, %s\n", r, reg);
    } else {
        printf("mov [rbp-%d], %s\n", offset, reg);
    }
}

// 変数を 0 にする命令を出す（割り当て済みならレジスタを 0 にする）
static void emit_zero_var(int offset) {
    const char* r = reg_name_for_offset(offset);
    if (r) {
        printf("mov %s, 0\n", r);
    } else {
        printf("mov qword ptr [rbp-%d], 0\n", offset);
    }
}

// グローバルの現在の値を reg へ読む命令を出す（step 113: 昇格して
// いればレジスタから、そうでなければ .bss から）
static void emit_mov_reg_from_gvar(const char* reg, int len, char* name) {
    const char* r = reg_name_for_global(len, name);
    if (r) {
        printf("mov %s, %s\n", reg, r);
    } else {
        printf("mov %s, ", reg);
        print_global_ref(len, name);
        printf("\n");
    }
}

// reg の値をグローバルへ書く命令を出す（step 113: 昇格していれば
// レジスタへ、そうでなければ .bss へ）
static void emit_mov_gvar_from_reg(int len, char* name, const char* reg) {
    const char* r = reg_name_for_global(len, name);
    if (r) {
        printf("mov %s, %s\n", r, reg);
    } else {
        printf("mov ");
        print_global_ref(len, name);
        printf(", %s\n", reg);
    }
}

// グローバルを 0 にする命令を出す（step 113: 昇格していれば
// レジスタを 0 にする。ムーブ元の後始末用）
static void emit_zero_gvar(int len, char* name) {
    const char* r = reg_name_for_global(len, name);
    if (r) {
        printf("mov %s, 0\n", r);
    } else {
        printf("mov qword ptr ");
        print_global_ref(len, name);
        printf(", 0\n");
    }
}

// プロローグで退避した callee-saved を復元する（復帰経路の直前で呼ぶ）
static void emit_restore_regs(void) {
    for (int i = 0; i < cg_nregvars; i++) {
        printf("mov %s, [rbp-%d]\n",
            cg_alloc_reg_names[cg_regvars[i].reg], cg_regvars[i].save_offset);
    }
}

// 割り当て解析用の変数情報（スロット番号はレイアウト層で引く）
typedef struct RaVar RaVar;
struct RaVar {
    int kind;     // 出現の型種別が統一できていればその値、-1 は未観測
    bool kind_bad; // 種別が食い違う・型の無い出現があった
    bool banned;   // 白リストから外れる使われ方があった
    bool in_loop;  // ループ内（深さ1以上）での出現があった
    long heat;     // ループの深さで重み付けした出現回数
};
static RaVar* ra_vars = NULL;
static int ra_nslots = 0;

static void ra_ban(int offset) {
    int s = layout_frame_slot_index(offset);
    if (s >= 1 && s < ra_nslots) {
        ra_vars[s].banned = true;
    }
}

static long ra_weight(int depth) {
    if (depth > 3) {
        depth = 3;
    }
    return 1L << (4 * depth);
}

// 本体の部分木を走査し、変数ごとの熱さと対象外の使われ方を集める。
// 子ノードの全フィールドを辿る（到達可能性の走査と同じ集合）。
// ループ（ND_WHILE / ND_FOR）の本体側は深さを増やして数える
static void ra_scan(Node* n, int depth) {
    for (; n; n = n->next) {
        switch (n->kind) {
            case ND_LVAR: {
                int s = layout_frame_slot_index(n->offset);
                if (s >= 1 && s < ra_nslots) {
                    RaVar* v = &ra_vars[s];
                    v->heat += ra_weight(depth);
                    if (depth >= 1) {
                        v->in_loop = true;
                    }
                    if (!n->type) {
                        v->kind_bad = true;
                    } else if (v->kind < 0) {
                        v->kind = n->type->kind;
                    } else if (v->kind != n->type->kind) {
                        v->kind_bad = true;
                    }
                }
                break;
            }
            case ND_UNARY:
                // `&x` と、rw 引数へ渡すためのアドレス取り（borrow_addr）
                // はスロットのアドレスが要る形
                if (n->op.unop == OP_ADDR && n->left_child
                        && n->left_child->kind == ND_LVAR) {
                    ra_ban(n->left_child->offset);
                }
                break;
            case ND_APPEND:
                // append は対象スロットのアドレス経由で書き戻す
                if (n->left_child && n->left_child->kind == ND_LVAR) {
                    ra_ban(n->left_child->offset);
                }
                break;
            case ND_LAMBDA:
                // 捕捉は生成時にスロットを直接読む
                for (Capture* c = n->captures; c; c = c->next) {
                    if (!c->src_is_env) {
                        ra_ban(c->src_offset);
                    }
                }
                break;
            default:
                break;
        }
        int inner = depth;
        if (n->kind == ND_WHILE || n->kind == ND_FOR) {
            inner = depth + 1;
        }
        ra_scan(n->left_child, depth);
        ra_scan(n->right_child, depth);
        ra_scan(n->cond, n->kind == ND_WHILE || n->kind == ND_FOR ? inner : depth);
        ra_scan(n->then, inner);
        ra_scan(n->els, depth);
        ra_scan(n->init, depth);
        ra_scan(n->inc, inner);
        ra_scan(n->body, inner);
        ra_scan(n->args, depth);
        ra_scan(n->drop_frees, depth);
    }
}

// step 186: 除算命令を伴う整数剰余をループ入口で一度だけ計算する。
typedef struct LoopInvariant LoopInvariant;
struct LoopInvariant {
    Node* loop;
    Node* mod;
    int offset;
    LoopInvariant* next;
};
static LoopInvariant* loop_invariants;

static Node* find_codegen_node(Node* list, bool skip_loops,
                               bool (*match)(Node*, void*), void* ctx) {
    for (Node* n = list; n; n = n->next) {
        if (match(n, ctx)) {
            return n;
        }
        if (n->kind == ND_LAMBDA
                || (skip_loops && (n->kind == ND_WHILE || n->kind == ND_FOR))) {
            continue;
        }
        Node* children[] = { n->left_child, n->right_child, n->cond, n->then,
                            n->els, n->init, n->inc, n->body, n->args,
                            n->drop_frees, n->reresolve };
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            Node* found = find_codegen_node(children[i], skip_loops, match, ctx);
            if (found) {
                return found;
            }
        }
    }
    return NULL;
}

static bool writes_invariant_local(Node* n, void* ctx) {
    int offset = *(int*)ctx;
    Node* left = n->left_child;
    if (n->kind == ND_FOR || n->kind == ND_MULTIASSIGN
            || n->kind == ND_ARROW_L || n->kind == ND_ARROW_R) {
        return true; // 書き込み先を明示する形に降りていない
    }
    if (left && left->kind == ND_LVAR && left->offset == offset
            && (n->kind == ND_ASSIGN || n->kind == ND_OPASSIGN
                || n->kind == ND_APPEND
                || (n->kind == ND_UNARY && n->op.unop == OP_ADDR))) {
        return true;
    }
    if (n->kind == ND_ASSIGN && left && left->kind == ND_TGROUP) {
        return true;
    }
    if (n->gen_clear_off == offset || n->ret_move_offset == offset
            || (n->kind == ND_LVAR && n->offset == offset && n->move_read)) {
        return true;
    }
    for (DropVar* d = n->scope_drops; d; d = d->next) {
        if (d->offset == offset) {
            return true;
        }
    }
    return false;
}

// step 210: 初期化とループの帰納法で剰余の被除数を制限する。
typedef struct BoundedMod BoundedMod;
struct BoundedMod {
    Node* expr;
    BoundedMod* next;
};
static BoundedMod* bounded_mods;

static bool plain_int_expr(Node* n, NodeKind kind) {
    return n && n->kind == kind && n->type && n->type->kind == TY_INT
        && !n->gen_clear_off && !n->move_read;
}

static int plain_int_local(Node* n) {
    return plain_int_expr(n, ND_LVAR) && !lvar_is_rw_param(n) ? n->offset : 0;
}

static int plain_int_assignment(Node* n) {
    if (!n || n->kind != ND_ASSIGN || n->scope_drops || n->drop_frees
            || n->drop_old || n->gen_old || n->gen_flag_off || n->multi_move
            || n->gen_clear_off || n->move_read) {
        return 0;
    }
    return plain_int_local(n->left_child);
}

static bool plain_block(Node* n) {
    return n && n->kind == ND_BLOCK && !n->scope_drops && !n->drop_frees
        && !n->gen_clear_off && !n->move_read;
}

static bool plan_bounded_mod(Node* first, void* ctx) {
    int a = plain_int_assignment(first);
    if (!a || !plain_int_expr(first->right_child, ND_NUM)) {
        return false;
    }
    Node* second = first->next;
    int b = plain_int_assignment(second);
    if (!b || a == b || !plain_int_expr(second->right_child, ND_NUM)) {
        return false;
    }

    // 整数 for の展開形では、定数の回数とカウンタを設定してから
    // while に入り、各反復の冒頭で反復変数の束縛と加算を行う。
    Node* loop = second->next;
    Node* setup = NULL;
    if (plain_block(loop)) {
        setup = loop->body;
        if (!plain_int_assignment(setup) || !plain_int_assignment(setup->next)
                || !plain_int_expr(setup->right_child, ND_NUM)
                || !plain_int_expr(setup->next->right_child, ND_NUM)) {
            return false;
        }
        loop = setup->next->next;
        if (!loop || loop->next || !loop->rl_proof || !loop->rl_counter) {
            return false;
        }
    }
    if (!loop || loop->kind != ND_WHILE || !plain_block(loop->then)
            || loop->scope_drops || loop->drop_frees || loop->gen_clear_off) {
        return false;
    }
    Node* body = loop->then;
    Node* advance = NULL;
    if (setup) {
        advance = body->body;
        if (!plain_block(advance) || !plain_block(advance->next) || advance->next->next) {
            return false;
        }
        body = advance->next;
    }

    // c = (a + b) % M; a = b; b = c
    Node* assign = body->body;
    int c = plain_int_assignment(assign);
    if (!c || c == a || c == b || plain_int_assignment(assign->next) != a
            || plain_int_assignment(assign->next->next) != b
            || assign->next->next->next
            || plain_int_local(assign->next->right_child) != b
            || plain_int_local(assign->next->next->right_child) != c) {
        return false;
    }
    Node* mod = assign->right_child;
    if (!plain_int_expr(mod, ND_BINOP) || mod->op.binop != OP_MOD
            || !plain_int_expr(mod->right_child, ND_NUM)
            || !plain_int_expr(mod->left_child, ND_BINOP)
            || mod->left_child->op.binop != OP_ADD) {
        return false;
    }
    Node* sum = mod->left_child;
    if (plain_int_local(sum->left_child) != a || plain_int_local(sum->right_child) != b) {
        return false;
    }
    long m = mod->right_child->val;
    long av = first->right_child->val;
    long bv = second->right_child->val;
    // 即値で減算できる法に限る。最大の和 2*(M-1) は signed 64-bit に収まる。
    if (m <= 0 || !fits_imm32(m) || (m & (m - 1)) == 0
            || av < 0 || av >= m || bv < 0 || bv >= m) {
        return false;
    }
    int locals[] = { a, b, c };
    for (size_t i = 0; i < sizeof(locals) / sizeof(*locals); i++) {
        int offset = locals[i];
        int slot = layout_frame_slot_index(offset);
        if (slot <= 0 || slot >= ra_nslots || ra_vars[slot].banned
                || ra_vars[slot].kind_bad || ra_vars[slot].kind != TY_INT
                || find_codegen_node(loop->cond, false, writes_invariant_local, &offset)
                || (setup && (plain_int_assignment(setup) == offset
                              || plain_int_assignment(setup->next) == offset
                              || find_codegen_node(advance->body, false,
                                                   writes_invariant_local, &offset)))) {
            return false;
        }
    }
    BoundedMod* plan = calloc(1, sizeof(BoundedMod));
    *plan = (BoundedMod){ mod, bounded_mods };
    bounded_mods = plan;
    return false;
}

static bool invariant_mod_candidate(Node* n, void* ctx) {
    if (n->kind != ND_BINOP || n->op.binop != OP_MOD
            || !n->type || n->type->kind != TY_INT) {
        return false;
    }
    Node* left = n->left_child;
    Node* right = n->right_child;
    if (left->kind != ND_LVAR || !left->type || left->type->kind != TY_INT
            || left->move_read || left->gen_clear_off || lvar_is_rw_param(left)
            || right->kind != ND_NUM || right->val <= 0
            || (right->val & (right->val - 1)) == 0) {
        return false;
    }
    int slot = layout_frame_slot_index(left->offset);
    // レジスタ割り当てと同じ関数全体のアドレス取り・捕捉の検査を
    // 使う。実際にレジスタを獲得できたかには依存しない。
    if (slot <= 0 || slot >= ra_nslots || ra_vars[slot].banned
            || ra_vars[slot].kind_bad || ra_vars[slot].kind != TY_INT) {
        return false;
    }
    Node* loop = ctx;
    int offset = left->offset;
    return !find_codegen_node(loop->cond, false, writes_invariant_local, &offset)
        && !find_codegen_node(loop->then, false, writes_invariant_local, &offset);
}

static bool plan_loop_invariant(Node* n, void* ctx) {
    if (n->kind != ND_WHILE) {
        return false;
    }
    // 入口の剰余で rax を使うので、条件が受け取った rax を読まずに
    // 評価を始める形に限る。
    Node* cond = n->cond;
    if (cond->kind == ND_BINOP && comparison_cc(cond->op.binop, true)) {
        cond = cond->left_child;
    }
    if (cond->kind != ND_LVAR && cond->kind != ND_NUM && cond->kind != ND_BOOL) {
        return false;
    }
    Node* mod = find_codegen_node(n->then, true, invariant_mod_candidate, n);
    if (mod) {
        int* offset = ctx;
        *offset = layout_next_frame_offset(*offset);
        LoopInvariant* plan = calloc(1, sizeof(LoopInvariant));
        *plan = (LoopInvariant){ n, mod, *offset, loop_invariants };
        loop_invariants = plan;
    }
    return false;
}

// ---- グローバルのレジスタ昇格（step 113） ----
//
// step 111 の割り当ては局所変数だけが対象で、トップレベル変数
// （グローバル）は .bss に残る。そのため「ファイル全体がトップ
// レベル文」という競プロの標準形では、最も熱い変数が割り当ての
// 恩恵を受けられなかった。意味論を変えずに同じ効果を出すため、
// プログラム全体を解析し、ちょうど1つの関数からしか触られない
// グローバルを、その関数の中で局所変数同然に扱ってレジスタへ
// 昇格させる。
//
// 昇格先は入口関数（__spell_init と引数なしの main）に限る。どちらも
// プロセス中に1回だけ実行されるため、入口で .bss から読み込んで
// レジスタに保持し続け、出口で書き戻さない形が安全に成立する
// （唯一のアクセス元が去った後の .bss の値は誰にも読まれない）。
// 通常の関数（複数回呼ばれうる・再帰しうる）は、呼び出しをまたいだ
// 古さ（特に自己再帰で外側フレームの保持値が古くなる問題）を
// 扱えないため v1 では対象外。また、入口関数がどこかの本体から
// 呼ばれている（再帰する main 等）場合も、再入で同じ問題が起きる
// ため、その関数のグローバルは昇格しない。
//
// 健全性の条件（1つでも当たれば昇格しない）:
//   - 2つ以上の関数から触られる（ラムダ本体・メソッドも別関数
//     として数える。到達可能性で刈られる関数も保守的に数える）
//   - アクセス元の中でアドレスを取られる（`&g`、rw 引数へ渡す
//     borrow_addr 包み。ポインタ経由のアクセスは追えないため）
//   - アクセス元の中で append の直接の対象になる（スロットの
//     アドレス経由で書き戻すため。step 111 の白リストと同じ）
//   - 型が int / 配列に統一できない
// 昇格したグローバルはドロップ対象にはしない（グローバルは元々
// プログラム終了まで生き、付け替え時の古い値の扱いも現行の
// グローバルと同じ経路を通す。違うのは値の置き場所だけ）

typedef struct GPromo GPromo;
struct GPromo {
    char* name;
    int len;
    Function* accessor; // 唯一のアクセス元（入口関数のいずれか）
};
static GPromo* gp_promos = NULL;
static int gp_npromos = 0;
static bool gp_scanned = false;

// アクセス元の集計用
typedef struct GAcc GAcc;
struct GAcc {
    char* name;
    int len;
    Function* first; // 最初に見つけたアクセス元
    bool multi;      // 2つ目以降の異なるアクセス元があった
};

static Function* gp_entry_init = NULL;
static Function* gp_entry_main = NULL;
static bool gp_entry_called = false; // 入口関数が本体から呼ばれている

static void gp_walk(Node* n, Function* fn, GAcc* accs, int naccs) {
    for (; n; n = n->next) {
        if (n->kind == ND_GVAR) {
            for (int i = 0; i < naccs; i++) {
                if (accs[i].len == n->len
                        && !memcmp(accs[i].name, n->name, n->len)) {
                    if (!accs[i].first) {
                        accs[i].first = fn;
                    } else if (accs[i].first != fn) {
                        accs[i].multi = true;
                    }
                    break;
                }
            }
        }
        if ((n->kind == ND_FUNCALL && !n->builtin)
                || n->kind == ND_FUNCREF) {
            // 入口関数への呼び出し・関数参照があると再入しうる
            Function* t = n->func ? n->func
                : find_plain_function(n->name, n->len);
            if (t && (t == gp_entry_init || t == gp_entry_main)) {
                gp_entry_called = true;
            }
        }
        gp_walk(n->left_child, fn, accs, naccs);
        gp_walk(n->right_child, fn, accs, naccs);
        gp_walk(n->cond, fn, accs, naccs);
        gp_walk(n->then, fn, accs, naccs);
        gp_walk(n->els, fn, accs, naccs);
        gp_walk(n->init, fn, accs, naccs);
        gp_walk(n->inc, fn, accs, naccs);
        gp_walk(n->body, fn, accs, naccs);
        gp_walk(n->args, fn, accs, naccs);
        gp_walk(n->drop_frees, fn, accs, naccs);
    }
}

// プログラム全体を1回だけ解析し、昇格可能なグローバルの一覧を作る
static void analyze_global_promotion(Function* prog) {
    if (gp_scanned) {
        return;
    }
    gp_scanned = true;
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn->klass) {
            continue;
        }
        if (fn->len == 12 && !memcmp(fn->name, "__spell_init", 12)) {
            gp_entry_init = fn;
        }
        if (fn->len == 4 && !memcmp(fn->name, "main", 4)
                && fn->nparams == 0) {
            gp_entry_main = fn;
        }
    }
    if (!gp_entry_init && !gp_entry_main) {
        return;
    }
    int ng = 0;
    for (LVar* v = globals; v; v = v->next) {
        ng++;
    }
    if (ng == 0) {
        return;
    }
    GAcc* accs = calloc(ng, sizeof(GAcc));
    int i = 0;
    for (LVar* v = globals; v; v = v->next, i++) {
        accs[i].name = v->name;
        accs[i].len = v->len;
    }
    for (Function* fn = prog; fn; fn = fn->next) {
        gp_walk(fn->body, fn, accs, ng);
    }
    if (gp_entry_called) {
        // 入口が再入しうるプログラムでは昇格しない。main が本体
        // から呼ばれると、そのプロローグが __spell_init を再び
        // 呼ぶため、main への呼び出しは __spell_init の再入でも
        // ある。__spell_init 単独への呼び出しでも、線引きを
        // 単純に保つため両入口とも対象から外す（保守的）
        free(accs);
        return;
    }
    int count = 0;
    for (int j = 0; j < ng; j++) {
        if (accs[j].first && !accs[j].multi
                && (accs[j].first == gp_entry_init
                    || accs[j].first == gp_entry_main)) {
            count++;
        }
    }
    if (count == 0) {
        free(accs);
        return;
    }
    gp_promos = calloc(count, sizeof(GPromo));
    gp_npromos = 0;
    for (int j = 0; j < ng; j++) {
        if (accs[j].first && !accs[j].multi
                && (accs[j].first == gp_entry_init
                    || accs[j].first == gp_entry_main)) {
            gp_promos[gp_npromos].name = accs[j].name;
            gp_promos[gp_npromos].len = accs[j].len;
            gp_promos[gp_npromos].accessor = accs[j].first;
            gp_npromos++;
        }
    }
    free(accs);
}

// アクセス元の中での昇格候補の集計（step 111 の RaVar のグローバル版）
typedef struct RaGVar RaGVar;
struct RaGVar {
    int kind;
    bool kind_bad;
    bool banned;
    bool in_loop;
    long heat;
    GPromo* promo;
};

static void gp_ra_ban(RaGVar* gs, int ngs, Node* gvar) {
    for (int i = 0; i < ngs; i++) {
        if (gs[i].promo->len == gvar->len
                && !memcmp(gs[i].promo->name, gvar->name, gvar->len)) {
            gs[i].banned = true;
            return;
        }
    }
}

static void gp_ra_scan(Node* n, int depth, RaGVar* gs, int ngs) {
    for (; n; n = n->next) {
        switch (n->kind) {
            case ND_GVAR: {
                for (int i = 0; i < ngs; i++) {
                    if (gs[i].promo->len == n->len
                            && !memcmp(gs[i].promo->name, n->name, n->len)) {
                        RaGVar* v = &gs[i];
                        v->heat += ra_weight(depth);
                        if (depth >= 1) {
                            v->in_loop = true;
                        }
                        if (!n->type) {
                            v->kind_bad = true;
                        } else if (v->kind < 0) {
                            v->kind = n->type->kind;
                        } else if (v->kind != n->type->kind) {
                            v->kind_bad = true;
                        }
                        break;
                    }
                }
                break;
            }
            case ND_UNARY:
                // `&g` と rw 引数へ渡すためのアドレス取りは、
                // スロットのアドレスが要る形
                if (n->op.unop == OP_ADDR && n->left_child
                        && n->left_child->kind == ND_GVAR) {
                    gp_ra_ban(gs, ngs, n->left_child);
                }
                break;
            case ND_APPEND:
                // append は対象スロットのアドレス経由で書き戻す
                if (n->left_child && n->left_child->kind == ND_GVAR) {
                    gp_ra_ban(gs, ngs, n->left_child);
                }
                break;
            default:
                break;
        }
        int inner = depth;
        if (n->kind == ND_WHILE || n->kind == ND_FOR) {
            inner = depth + 1;
        }
        gp_ra_scan(n->left_child, depth, gs, ngs);
        gp_ra_scan(n->right_child, depth, gs, ngs);
        gp_ra_scan(n->cond, n->kind == ND_WHILE || n->kind == ND_FOR ? inner : depth, gs, ngs);
        gp_ra_scan(n->then, inner, gs, ngs);
        gp_ra_scan(n->els, depth, gs, ngs);
        gp_ra_scan(n->init, depth, gs, ngs);
        gp_ra_scan(n->inc, inner, gs, ngs);
        gp_ra_scan(n->body, inner, gs, ngs);
        gp_ra_scan(n->args, depth, gs, ngs);
        gp_ra_scan(n->drop_frees, depth, gs, ngs);
    }
}

// 関数のレジスタ割り当てを決める。本体の生成前に1回だけ呼ぶ
static int analyze_regalloc(Function* fn) {
    cg_nregvars = 0;
    int nslots = layout_stack_words(fn->stack_size) + 2;
    ra_vars = calloc(nslots, sizeof(RaVar));
    ra_nslots = nslots;
    for (int i = 0; i < nslots; i++) {
        ra_vars[i].kind = -1;
    }
    ra_scan(fn->body, 0);
    // 昇格候補のグローバル（step 113）: この関数が唯一のアクセス元
    // になっているものだけを、ローカルと同じ物差しで集計する
    RaGVar* ra_gvars = NULL;
    int ngs = 0;
    for (int i = 0; i < gp_npromos; i++) {
        if (gp_promos[i].accessor == fn) {
            ngs++;
        }
    }
    if (ngs > 0) {
        ra_gvars = calloc(ngs, sizeof(RaGVar));
        int gi = 0;
        for (int i = 0; i < gp_npromos; i++) {
            if (gp_promos[i].accessor == fn) {
                ra_gvars[gi].kind = -1;
                ra_gvars[gi].promo = &gp_promos[i];
                gi++;
            }
        }
        gp_ra_scan(fn->body, 0, ra_gvars, ngs);
    }
    // 候補（ローカルと昇格グローバル）を熱い順に並べ、上位5個を
    // 取る（レジスタ枠は共有）。同点の決め方は決定的にする:
    // ローカルを先に、ローカル同士はオフセット順、グローバル
    // 同士は名前順
    int cand_off[5];
    long cand_heat[5];
    GPromo* cand_promo[5];
    int ncand = 0;
    // 候補（heat, off, promo）を上位リストへ挿入する
    // off はローカルのフレームオフセット、promo はグローバルのとき
    // 非 NULL（off は使わない）
    for (int pass = 0; pass < 2; pass++) {
        int count = pass == 0 ? nslots - 1 : ngs;
        for (int idx = 0; idx < count; idx++) {
            long heat;
            int off = -1;
            GPromo* promo = NULL;
            if (pass == 0) {
                RaVar* v = &ra_vars[idx + 1];
                if (v->kind_bad || v->banned || v->heat == 0 || !v->in_loop) {
                    continue;
                }
                if (v->kind != TY_INT && v->kind != TY_ARRAY) {
                    continue;
                }
                int pi = idx;
                if (pi < fn->nparams) {
                    // 借用引数はスロットの中身の意味が通常と違うため
                    // 対象外。型は出現側でなく引数宣言で確定させる
                    if (fn->param_borrow[pi] != BORROW_NONE) {
                        continue;
                    }
                    Type* pt = fn->param_types[pi];
                    if (!pt || pt->kind != (TypeKind)v->kind) {
                        continue;
                    }
                }
                heat = v->heat;
                off = layout_frame_slot_offset(idx + 1);
            } else {
                RaGVar* v = &ra_gvars[idx];
                if (v->kind_bad || v->banned || v->heat == 0 || !v->in_loop) {
                    continue;
                }
                if (v->kind != TY_INT && v->kind != TY_ARRAY) {
                    continue;
                }
                heat = v->heat;
                promo = v->promo;
            }
            int pos = ncand;
            for (int i = 0; i < ncand; i++) {
                bool before;
                if (heat != cand_heat[i]) {
                    before = heat > cand_heat[i];
                } else if ((promo == NULL) != (cand_promo[i] == NULL)) {
                    before = promo == NULL;
                } else if (!promo) {
                    before = off < cand_off[i];
                } else if (promo->len != cand_promo[i]->len) {
                    before = promo->len < cand_promo[i]->len;
                } else {
                    before = memcmp(promo->name, cand_promo[i]->name,
                                 promo->len) < 0;
                }
                if (before) {
                    pos = i;
                    break;
                }
            }
            if (pos < 5) {
                int top = ncand < 5 ? ncand : 4;
                for (int i = top; i > pos; i--) {
                    cand_off[i] = cand_off[i - 1];
                    cand_heat[i] = cand_heat[i - 1];
                    cand_promo[i] = cand_promo[i - 1];
                }
                cand_off[pos] = off;
                cand_heat[pos] = heat;
                cand_promo[pos] = promo;
                if (ncand < 5) {
                    ncand++;
                }
            }
        }
    }
    for (int i = 0; i < ncand; i++) {
        cg_regvars[i].offset = cand_off[i];
        cg_regvars[i].reg = i;
        cg_regvars[i].save_offset = layout_frame_offset_after(fn->stack_size, i + 1);
        cg_regvars[i].gname = cand_promo[i] ? cand_promo[i]->name : NULL;
        cg_regvars[i].glen = cand_promo[i] ? cand_promo[i]->len : 0;
    }
    cg_nregvars = ncand;
    int frame_end = fn->stack_size + layout_align_frame_bytes(ncand * layout_word_bytes());
    find_codegen_node(fn->body, false, plan_loop_invariant, &frame_end);
    find_codegen_node(fn->body, false, plan_bounded_mod, NULL);
    free(ra_vars);
    ra_vars = NULL;
    ra_nslots = 0;
    free(ra_gvars);
    return frame_end;
}

// __rt_spell_free_array を出すかどうか（step 101。到達可能性の
// 走査と生成の両方から立てるため、ここで宣言する）
static int cg_used_free_array;

// inf の実行時エラーのスタブを出すかどうか（step 112）
static int cg_used_inf_error;

// 添え字の範囲外エラーのスタブを出すかどうか（step 114）
static int cg_used_index_error;

// 分解代入の個数不一致エラーのスタブを出すかどうか（step 156）
static int cg_used_unpack_error;

// 負のシフト量エラーのスタブを出すかどうか（step 169）
static int cg_used_shift_error;

// ---- debug モードの実行時エラー位置（step 142） ----
//
// debug モードでは、範囲外・inf のエラー地点ごとに専用のスタブ
// （__spell_dbgerr<番号>）を用意し、チェック地点からはそこへ飛ぶ。地点
// スタブは「行番号（ebx）・ファイル名へのポインタ（r12）・
// ファイル名の長さ（r13）」を積んで共通のエラースタブへ飛び、
// エラースタブはメッセージの後ろへ「（ファイル名: 行行目）」を
// 続けて出す。チェック地点の実行経路には条件跳躍の飛び先が
// 変わるだけで、追加の命令は入らない。submit モードでは地点を
// 記録せず、生成コードは従来とバイト単位で同一になる
typedef struct DbgSite DbgSite;
struct DbgSite {
    int label;
    int line;
    int from_prelude;
    int is_inf;
    int is_unpack;
    int is_shift;
    DbgSite* next;
};
static DbgSite* cg_dbg_sites;
static DbgSite* cg_dbg_sites_tail;
static int cg_dbg_nsites;

// 位置表示の断片（地点スタブ・エラースタブ共用）
static const char DBG_LOC_OPEN[] = "（";
static const char DBG_LOC_COLON[] = ": ";
static const char DBG_LOC_TAIL[] = "行目）\n";

// エラー地点を記録し、その地点専用スタブのラベル番号を返す
static int new_dbg_site(Node* node, int is_inf) {
    DbgSite* s = calloc(1, sizeof(DbgSite));
    s->label = ++cg_dbg_nsites;
    s->line = node && node->tok ? node->tok->line : 0;
    s->from_prelude = cg_current_fn && cg_current_fn->from_prelude;
    s->is_inf = is_inf;
    if (cg_dbg_sites_tail) {
        cg_dbg_sites_tail->next = s;
    } else {
        cg_dbg_sites = s;
    }
    cg_dbg_sites_tail = s;
    return s->label;
}

// 分解代入の長さチェック地点（step 156）: 飛び先が個数不一致の
// スタブになること以外は添え字・inf の地点と同じ
static int new_dbg_site_unpack(Node* node) {
    int label = new_dbg_site(node, 0);
    cg_dbg_sites_tail->is_unpack = 1;
    return label;
}

// 負のシフト量のチェック地点（step 169）
static int new_dbg_site_shift(Node* node) {
    int label = new_dbg_site(node, 0);
    cg_dbg_sites_tail->is_shift = 1;
    return label;
}

// 関数呼び出しの引数レジスタ（System V ABI の順）
static char* arg_regs[] = {
    "rdi",
    "rsi",
    "rdx",
    "rcx",
    "r8",
    "r9",
};

// ---- ラベルと呼び出し ----

// ジェネリックな実体化は class$Box$int のようなラベルになる。型の
// 同一性がラベルに正しく織り込まれないと、別々の実体化が同じ
// シンボル名になって重複定義になる（step 158: タプル要素の配列2種
// の sort がどちらも array$unknown.sort になった）。そのため全ての
// 型種を区別できる形で出す。個数が自由に変わるタプルと関数型は
// 個数を先に置いて連結の曖昧さをなくす。クラス型には型種接頭辞
// class$ を付ける: 接頭辞がないと、宣言可能な小文字クラス名
// （tuple / var / void / addr / char / unknown 等）の実体化ラベルが
// 他の型種のラベルと同じ字面になり得る（例: class var<T> の
// var$int と型変数の var$T、class tuple_0 の解放ヘルパ
// __rt_spell_free_tuple_0 とタプル型の解放ヘルパの衝突は実測で
// アセンブル失敗になった）。識別子に $ は含まれないため、
// class$<クラス名>$<型引数...> の形は型種をまたいでも単射になる
// （クラス同士は型引数の個数が宣言で固定されるため連結も曖昧に
// ならない）。なお配列型のメソッドは prelude の array クラスの
// 実体化として出るため class$array$<要素型> になり、仮に同名の
// ユーザークラスが宣言できれば字面は重なるが、array / str / int /
// bool 等の prelude クラス名は再定義が「既に定義されています」で
// 弾かれるため到達しない
static void print_type_label(Type* t) {
    if (!t) {
        printf("unknown");
        return;
    }
    switch (t->kind) {
        case TY_INT:
            printf("int");
            break;
        case TY_INF:
            printf("inf");
            break;
        case TY_CHAR:
            printf("char");
            break;
        case TY_VOID:
            printf("void");
            break;
        case TY_ARRAY:
            printf("array$");
            print_type_label(t->elem);
            break;
        case TY_TUPLE:
            printf("tuple$%d", t->count);
            for (int i = 0; i < t->count; i++) {
                printf("$");
                print_type_label(t->elems[i]);
            }
            break;
        case TY_CLASS:
            printf("class$%.*s", t->klass->len, t->klass->name);
            for (int i = 0; i < t->targ_count; i++) {
                printf("$");
                print_type_label(t->targs[i]);
            }
            break;
        case TY_VAR:
            printf("var$%.*s", t->len, t->name);
            break;
        case TY_FUNC:
            // 引数の個数も出す。個数が無いと、例えば
            // fn() -> fn(int) -> str と fn(fn() -> int) -> str の
            // ように別の型が同じ表記に潰れてしまう
            printf("fn$%d", t->func_nparams);
            for (int i = 0; i < t->func_nparams; i++) {
                printf("$");
                print_type_label(t->func_params[i]);
            }
            printf("$");
            print_type_label(t->func_ret);
            break;
        case TY_ADDR:
            printf("addr$");
            print_type_label(t->elem);
            break;
        default:
            // TY_UNKNOWN。本当に型が分からない要素（空配列リテラル等）
            printf("unknown");
            break;
    }
}

static void print_klass_label(Class* klass) {
    // 型ラベルの TY_CLASS と同じ class$ 接頭辞（単射性の理由は
    // print_type_label のコメント参照）。メソッドラベルと
    // __rt_spell_free_<クラス> ヘルパ名の両方がここを通る
    printf("class$%.*s", klass->len, klass->name);
    if (klass->origin) {
        for (int i = 0; i < klass->targ_count; i++) {
            printf("$");
            print_type_label(klass->targs[i]);
        }
    }
}

// ---- ユーザー由来シンボルの接頭辞（step 78） ----
//
// グローバル変数と素の関数の名前は、そのままだと asm のラベルや
// [rip + 名前] の参照になる。名前が x86 のレジスタ名（si, sp, ax,
// rip, xmm0 など）と一致すると、アセンブラが組み立てを拒否したり、
// `call si` がレジスタ間接呼び出しに化けて実行時に落ちたりする。
// そこでユーザー由来のシンボルには種別ごとの接頭辞を付ける:
//   グローバル変数 … spell_g_<名前>
//   素の関数       … spell_f_<名前>
// 接頭辞まで含めた形は、ユーザー識別子にもレジスタ名にもコンパイラ
// 内部のシンボル（__spell_* / __rt_spell_*）にも一致しないため、
// 接頭辞を付ける変換は単射になる。種別ごとに接頭辞を分けるのは、
// 変数と関数が同名でも衝突しないようにするため。
// メソッドのラベルは `クラス.メソッド` で必ずドットを含み、
// ジェネリクスの実体化ラベルは `$` を含むので、どちらもレジスタ名
// にはなり得ず対象外。main と __spell_init は、リンカ（C の入口）と
// ドライバ（main の本体から __spell_init を呼ぶ）の都合で変えない。
// libc の外部シンボル（malloc 等）も変えない

static bool is_entry_symbol(int len, char* name) {
    return (len == 4 && !memcmp(name, "main", 4))
        || (len == 12 && !memcmp(name, "__spell_init", 12))
        || (len == 20 && !memcmp(name, "__spell_prelude_init", 20));
}

// 素の関数のラベルを出す（定義・呼び出し・関数参照で共用する）
static void print_func_label(int len, char* name) {
    if (is_entry_symbol(len, name)) {
        printf("%.*s", len, name);
    } else {
        printf("spell_f_%.*s", len, name);
    }
}

// グローバル変数のラベルを出す（定義と全ての参照で共用する）
static void print_global_label(int len, char* name) {
    printf("spell_g_%.*s", len, name);
}

// [rip + グローバル変数] の参照を出す
static void print_global_ref(int len, char* name) {
    printf("[rip + ");
    print_global_label(len, name);
    printf("]");
}

// 名前がプログラム内の素の関数（prelude の関数を含む）を指すか。
// 指さない名前は libc 側の外部シンボルとしてそのまま出す
static bool is_plain_func_name(int len, char* name) {
    return find_plain_function(name, len) != NULL;
}

// call 命令の宛先だけを出す（整列は emit_call_pre / emit_call_post
// が担当する、step 129）。klass があればメソッド呼び出し。
// mangle が真なら、素の関数のラベルとして接頭辞つきで出す
static void print_call_target(Class* klass, int len, char* name, bool mangle) {
    printf("call ");
    if (klass) {
        print_klass_label(klass);
        printf(".");
        printf("%.*s\n", len, name);
    } else if (mangle) {
        print_func_label(len, name);
        printf("\n");
    } else {
        printf("%.*s\n", len, name);
    }
}

static void emit_call_mangled(int label, Class* klass, int len, char* name, bool mangle) {
    // label は実行時ダンスの廃止で不要になった（呼び出し側の採番は
    // そのままにしてある）
    (void)label;
    // メソッド（klass つき）と接頭辞つきで解決される素の関数は
    // 非可変長が確定している。未解決の外部名だけ名前で判定する
    bool need_al = !klass && !mangle && call_name_needs_al(len, name);
    bool adjusted = emit_call_pre(need_al);
    print_call_target(klass, len, name, mangle);
    emit_call_post(adjusted);
}

static void emit_call(int label, Class* klass, int len, char* name) {
    emit_call_mangled(label, klass, len, name, false);
}

// ---- step 91: オーバーロード対応のラベル ----

// 同じ所属・同じ名前の定義が他にもあるか。所属はクラスのポインタで
// 見る: 実体化されたクラスは型引数ごとに別物で、ラベルにも型引数が
// 入るため、ポインタが違えばラベルは衝突しない
static bool fn_overloaded(Function* fn) {
    for (Function* o = cg_functions; o; o = o->next) {
        if (o != fn && o->klass == fn->klass && o->len == fn->len && !memcmp(o->name, fn->name, fn->len)) {
            return true;
        }
    }
    return false;
}

// 署名つきラベル用の型表記。step 158 で print_type_label 自体が
// 全型種を区別できる形になったため、そのまま委譲する
static void print_sig_type_label(Type* t) {
    print_type_label(t);
}

// オーバーロードの接尾辞: $<引数の個数>$<型>$<型>...。個数を先に置く
// ことで、型ラベルの連結が曖昧にならないようにする
static void print_sig_suffix(Function* fn) {
    int off = fn->klass ? 1 : 0;
    printf("$%d", fn->nparams - off);
    for (int i = off; i < fn->nparams; i++) {
        printf("$");
        print_sig_type_label(fn->param_types[i]);
    }
}

// 解決済みの関数1件のラベルを出す（定義・呼び出し・関数参照で共用）。
// 入口シンボル（引数なしの main / __spell_init）は従来どおり裸の名前、
// オーバーロードグループの関数は署名の接尾辞つき、それ以外は従来の
// 形のまま（生成コードの無用な差分を避ける）
static void print_func_label_fn(Function* fn) {
    if (fn->klass) {
        print_klass_label(fn->klass);
        printf(".%.*s", fn->len, fn->name);
        if (fn_overloaded(fn)) {
            print_sig_suffix(fn);
        }
        return;
    }
    if (is_entry_symbol(fn->len, fn->name) && fn->nparams == 0) {
        printf("%.*s", fn->len, fn->name);
        return;
    }
    printf("spell_f_%.*s", fn->len, fn->name);
    if (fn_overloaded(fn)) {
        print_sig_suffix(fn);
    }
}

static void print_call_target_fn(Function* fn) {
    printf("call ");
    print_func_label_fn(fn);
    printf("\n");
}

// emit_call_mangled の関数渡し版（整列の処理は同じ）。
// 解決済みの関数は非可変長なので AL は出さない
static void emit_call_func(int label, Function* fn) {
    (void)label;
    bool adjusted = emit_call_pre(false);
    print_call_target_fn(fn);
    emit_call_post(adjusted);
}

// r11 に入っているコードポインタへの間接呼び出し（値経由の呼び出し用）。
// 境界調整は rax と rsp だけを使い、引数レジスタと r10（環境）・r11 を壊さない。
// 指す先は spell の関数・ラムダなので非可変長で、AL は出さない
static void emit_call_reg(int label) {
    (void)label;
    bool adjusted = emit_call_pre(false);
    printf("call r11\n");
    emit_call_post(adjusted);
}


// ---- キャッシュ付き区間和（step 164） ----
//
// `sum(範囲)` を使うプログラムでだけ、配列ヘッダが
// [cache][cap][len] の3ワードになる（layout 層が決める）。
// cache は累積和配列（長さ+1 ワード、cache[i] = 先頭 i 要素の和）
// へのポインタで、0 は未構築、1 は「要素アドレスが逃げたため
// キャッシュ禁止」の番兵、それ以外が構築済みキャッシュ。
// 配列の中身・長さが変わる経路では、格納の直前に
// emit_rangesum_invalidate でキャッシュを解放して 0 に戻す
// （番兵 1 は保持する）。コピー先のヘッダは常に 0 で始め、
// 配列の解放ではキャッシュも解放する。使用が無いプログラムでは
// これらの生成は一切出ず、ヘッダも従来形のままになる

static bool cg_rangesum_active(void) {
    return layout_rangesum_cache_active();
}

// この型の配列が区間和キャッシュを持ちうるか。キャッシュを
// 構築するのは [int] だけだが、要素型不明・型変数の配列も
// 実行時は [int] でありうるため無効化の対象に含める
static bool cg_array_may_cache(Type* t) {
    // 基底の型が分からない添え字（型不明の引数等）は対象にしない:
    // 実行時にタプルやクラス実体でありうる値の「ヘッダ」を触ると
    // 壊れるため。型不明のまま渡された [int] の要素書き換えは
    // 無効化できないが、その形は型注釈で [int] と明示すれば
    // 通常経路に乗る
    if (!t || t->kind != TY_ARRAY || !t->elem) {
        return false;
    }
    return t->elem->kind == TY_INT || t->elem->kind == TY_UNKNOWN
        || t->elem->kind == TY_VAR;
}

// ブロック先頭 base のヘッダへ cap / len を書く。キャッシュ
// 有効時は先頭ワード（キャッシュ）を 0 にする。無効時の出力は
// 従来の2行と同一
static void emit_array_header_init(const char* base, const char* cap,
        const char* len) {
    if (cg_rangesum_active()) {
        printf("mov qword ptr [%s], 0\n", base);
        printf("mov [%s+%d], %s\n", base, layout_array_cap_offset(), cap);
        printf("mov [%s+%d], %s\n", base, layout_array_len_offset(), len);
    } else {
        printf("mov [%s], %s\n", base, cap);
        printf("mov [%s+%d], %s\n", base, layout_word_bytes(), len);
    }
}

static void emit_array_header_init_zero(const char* base) {
    if (cg_rangesum_active()) {
        printf("mov qword ptr [%s], 0\n", base);
        printf("mov qword ptr [%s+%d], 0\n", base, layout_array_cap_offset());
        printf("mov qword ptr [%s+%d], 0\n", base, layout_array_len_offset());
    } else {
        printf("mov qword ptr [%s], 0\n", base);
        printf("mov qword ptr [%s+%d], 0\n", base, layout_word_bytes());
    }
}

// base（要素0の位置）のキャッシュを無効化する。未構築（0）と
// 番兵（1）はそのまま、構築済みだけ解放して 0 に戻す。save1 /
// save2 は free 呼び出しをまたいで保持するレジスタ（NULL 可）。
// ホットパスでは cmp + jbe の2命令だけが残る
static void emit_rangesum_invalidate(const char* base, const char* save1,
        const char* save2) {
    if (!cg_rangesum_active()) {
        return;
    }
    int label = new_label();
    printf("cmp qword ptr [%s-%d], 1\n", base, layout_array_header_bytes());
    printf("jbe .Lrangesum_keep%d\n", label);
    if (save1) emit_push(save1);
    if (save2) emit_push(save2);
    printf("mov rdi, [%s-%d]\n", base, layout_array_header_bytes());
    printf("mov qword ptr [%s-%d], 0\n", base, layout_array_header_bytes());
    emit_call(new_label(), NULL, 4, "free");
    if (save2) emit_pop(save2);
    if (save1) emit_pop(save1);
    printf(".Lrangesum_keep%d:\n", label);
}

// 要素アドレスが逃げる地点（`&a[i]`・rw 要素引数）で、対象配列を
// キャッシュ禁止（番兵 1）にする。構築済みキャッシュは解放する。
// 以後の区間和は直接計算になり、ポインタ経由の書き込みが
// キャッシュを古くすることはない。save1 は保持するレジスタ
static void emit_rangesum_disable(const char* base, const char* save1) {
    if (!cg_rangesum_active()) {
        return;
    }
    int label = new_label();
    printf("cmp qword ptr [%s-%d], 1\n", base, layout_array_header_bytes());
    printf("je .Lrangesum_off%d\n", label);
    if (save1) emit_push(save1);
    printf("mov rdi, [%s-%d]\n", base, layout_array_header_bytes());
    printf("mov qword ptr [%s-%d], 1\n", base, layout_array_header_bytes());
    emit_call(new_label(), NULL, 4, "free");
    if (save1) emit_pop(save1);
    printf(".Lrangesum_off%d:\n", label);
}

// ---- アドレスの生成 ----

// スタック上の引数を arg_regs[offset] から逆順に pop する
static void pop_args(int n, int offset) {
    for (int i = n - 1; i >= 0; i--) {
        emit_pop(arg_regs[i + offset]);
    }
}

// 配列要素のストライドはレイアウト層が返す（step 161）。現行は
// [char] の要素だけ1バイトで、それ以外は1ワード

// 型の最も内側の要素が char かどうか（複製ヘルパの葉フラグ用、
// step 104）。[[char]] のような入れ子でも葉は1バイト格納
static int type_leaf_is_char(Type* t) {
    while (t && t->kind == TY_ARRAY) {
        t = t->elem;
    }
    return t && t->kind == TY_CHAR ? 1 : 0;
}

// 左から一度ずつ評価し、対象を rax、添え字を rdi に置く。
static void gen_index_pair(Node* base, Node* index) {
    if (index->kind == ND_LVAR && !lvar_is_rw_param(index)
            && !index->move_read && !index->gen_clear_off) {
        gen_rax(base);
        emit_mov_reg_from_var("rdi", index->offset);
    } else {
        gen(base);
        gen(index);
        emit_pop("rdi");
        emit_pop("rax");
    }
}

static void emit_index_bounds(Node* node, Node* index) {
    // 添え字の許可範囲（step 114、step 86 の回り込みを置き換え）:
    // 長さ len に対して -len..len-1 のみ許可する。正規化は、
    // 負なら len を足すだけ（割り算・剰余は使わない）。範囲外は
    // __rt_spell_index_error へ飛んで異常終了する。長さは要素0
    // の8バイト手前にある。長さ 0 のときは許可範囲が空なので、
    // 全ての添え字が範囲外になる（step 86 までは未定義だった）。
    // 正規化後も負のまま（= -len 未満だった）添え字は、符号なし
    // 比較では大きな値として弾かれる。idx_trusted のアクセス
    // （内部生成と、型検査で範囲内を証明済みのもの）は確認も
    // 正規化も出さない
    cg_used_index_error = 1;
    long cv;
    if (const_int_value(index, &cv) && cv >= 0) {
        // 非負の定数添え字: 上限との比較だけでよい
        printf("mov rcx, [rax-%d]\n", layout_word_bytes());
        printf("cmp rdi, rcx\n");
        if (spell_debug_mode) {
            // debug モード（step 142）: 地点スタブ経由で位置を運ぶ
            printf("jge __spell_dbgerr%d\n", new_dbg_site(node, 0));
        } else {
            printf("jge __rt_spell_index_error\n");
        }
    } else {
        int label_pos = new_label();
        printf("mov rcx, [rax-%d]\n", layout_word_bytes());
        printf("test rdi, rdi\n");
        printf("jns .Lidxpos%d\n", label_pos);
        printf("add rdi, rcx\n");
        printf(".Lidxpos%d:\n", label_pos);
        printf("cmp rdi, rcx\n");
        if (spell_debug_mode) {
            printf("jae __spell_dbgerr%d\n", new_dbg_site(node, 0));
        } else {
            printf("jae __rt_spell_index_error\n");
        }
    }
}

// 境界検査後、rax に配列先頭、rdi に正規化済みの添え字を残す。
// push_base は格納時のキャッシュ無効化に使う。
static void gen_index_operands(Node* node, bool push_base) {
    gen_index_pair(node->left_child, node->right_child);
    if (push_base) {
        emit_push("rax");
    }
    if (node->left_child->type && node->left_child->type->kind == TY_ARRAY
            && !node->idx_trusted) {
        emit_index_bounds(node, node->right_child);
    }
}

static int emit_index_scale(int stride) {
    if (stride == 1 || stride == 2 || stride == 4 || stride == 8) {
        return stride;
    }
    printf("imul rdi, %d\n", stride);
    return 1;
}

static void gen_index_access(Node* node, bool push_base, bool load) {
    gen_index_operands(node, push_base);
    int stride = layout_array_elem_stride(node->left_child->type);
    int scale = emit_index_scale(stride);
    // 左辺値とインラインタプルは要素領域のアドレスを使う。
    if (!load) {
        printf("lea rax, [rax+rdi*%d]\n", scale);
    } else if (stride == 1) {
        printf("movzx rax, byte ptr [rax+rdi]\n");
    } else {
        printf("mov rax, [rax+rdi*%d]\n", scale);
    }
}

// 左辺値のアドレスを push する。push_base のときは、添え字対象に
// 限り要素アドレスの下に配列先頭も push する（step 164）
static void gen_addr_base(Node* node, bool push_base) {
    if (node->kind == ND_GVAR) {
        // レジスタへ昇格したグローバル（step 113）はアドレスを
        // 持たない。白リストでアドレスを取る使われ方を全て対象外
        // にしてあるため、ここへの到達は解析の漏れを意味する
        if (reg_name_for_global(node->len, node->name)) {
            error_internal("レジスタ昇格済みグローバルのアドレスは生成できません");
        }
        printf("lea rax, ");
        print_global_ref(node->len, node->name);
        printf("\n");
        emit_push("rax");
        return;
    }
    if (node->kind == ND_LVAR) {
        // レジスタ割り当て済みの変数（step 111）はアドレスを持たない。
        // 白リストでアドレスを取る使われ方を全て対象外にしてあるため、
        // ここへの到達は解析の漏れを意味する
        if (reg_name_for_offset(node->offset)) {
            error_internal("レジスタ割り当て済み変数のアドレスは生成できません");
        }
        // rw 引数（step 106）: スロットには呼び出し側のスロットの
        // アドレスが入っているので、それが変数そのもののアドレス
        if (lvar_is_rw_param(node)) {
            printf("mov rax, [rbp-%d]\n", node->offset);
            emit_push("rax");
            return;
        }
        printf("mov rax, rbp\n");
        printf("sub rax, %d\n", node->offset);
        emit_push("rax");
        return;
    }
    if (node->kind == ND_CAPVAR) {
        Capture* cap = cg_cap_for_offset(node->offset);
        int boff = cap ? cap->env_byte_offset : node->offset;
        // 環境ポインタ（フレームに退避済み）＋環境内のスロットオフセット
        printf("mov rax, [rbp-%d]\n", current_env_offset);
        printf("add rax, %d\n", boff);
        emit_push("rax");
        return;
    }
    if (node->kind == ND_UNARY && node->op.unop == OP_DEREF) {
        gen(node->left_child);
        return;
    }
    if (node->kind == ND_INDEX) {
        gen_index_access(node, push_base, false);
        emit_push("rax");
        return;
    }
    if (node->kind == ND_MEMBER) {
        gen(node->left_child);
        emit_pop("rax");
        printf("add rax, %d\n", node->offset);
        emit_push("rax");
        return;
    }
    error_internal("代入の処理で想定外の形式を検出しました");
}

// ---- 式と文の生成 ----

static void gen_addr(Node* node) {
    gen_addr_base(node, false);
}

static void gen_unary(Node* node) {
    switch (node->op.unop) {
        case OP_ADDR: {
            Node* t = node->left_child;
            if (t->type && cg_tuple_eligible(t->type) && !node->borrow_addr) {
                // addr(対象タプル) は成分ワード領域そのものを指す
                if (t->kind == ND_LVAR && cg_inline_local(t->offset)) {
                    printf("lea rax, [rbp-%d]\n", cg_inline_local(t->offset)->storage_offset);
                    emit_push("rax");
                } else if (t->kind == ND_INDEX) {
                    gen_addr(t);
                } else if (t->kind == ND_UNARY && t->op.unop == OP_DEREF) {
                    gen(t->left_child);
                } else if (t->kind == ND_TINDEX) {
                    gen_rax_tindex(t);
                    emit_push("rax");
                } else {
                    // 型不明スロット等の箱ポインタ
                    gen_addr(t);
                    emit_pop("rax");
                    printf("mov rax, [rax]\n");
                    emit_push("rax");
                }
            } else if (cg_rangesum_active() && t->kind == ND_INDEX
                    && cg_array_may_cache(t->left_child->type)) {
                // step 164: [int] の要素アドレスが逃げる地点。対象
                // 配列をキャッシュ禁止にして、ポインタ・rw 要素引数
                // 経由の書き込みが累積和を古くしないようにする
                gen_addr_base(t, true);
                emit_pop("rax");
                emit_pop("rcx");
                emit_rangesum_disable("rcx", "rax");
                emit_push("rax");
            } else {
                gen_addr(t);
            }
            // step 125: アドレス取得はエスケープ事象。アドレス値は
            // スタックに残したまま、所有フラグだけを落とす
            emit_gen_clear(node);
            break;
        }
        case OP_DEREF:
            gen(node->left_child);
            emit_pop("rax");
            if (!(node->type && cg_tuple_eligible(node->type))) {
                printf("mov rax, [rax]\n");
            }
            emit_push("rax");
            break;
        case OP_BITNOT:
            gen(node->left_child);
            emit_pop("rax");
            printf("not rax\n");
            emit_push("rax");
            break;
        case OP_NOT:
            gen(node->left_child);
            emit_pop("rax");
            printf("cmp rax, 0\n");
            printf("sete al\n");
            printf("movzb rax, al\n");
            emit_push("rax");
            break;
        default:
            error_internal("単項演算の処理で想定外の演算子を検出しました");
    }
}

// ムーブ元の変数を 0 にする（step 101 残件の複数代入ムーブと
// step 102 の last-use ムーブで共用）。値はすでに移し終わって
// いる前提で呼ぶ
static void emit_zero_move_src(Node* src) {
    if (src->kind == ND_LVAR) {
        emit_zero_var(src->offset);
    } else if (src->kind == ND_GVAR) {
        emit_zero_gvar(src->len, src->name);
    }
}

static void emit_scalar_store(Node* left) {
    if (left->kind == ND_INDEX
            && layout_array_elem_stride(left->left_child->type) == 1) {
        // [char] の要素への書き込みは下位1バイトだけ（step 104）
        printf("mov byte ptr [rax], dil\n");
    } else {
        printf("mov [rax], rdi\n");
    }
}

static void gen_assign(Node* node) {
    // 複数代入の旧値退避（multi_save）は値のコピーではなく、旧い
    // 箱ポインタの所有移転。成分コピーにすると、未初期化の
    // グローバルタプル（NULL 箱）から読んで落ちるうえ、解放対象
    // が複写側にずれて元の箱が漏れる。素のワード格納に倒す
    Type* tt = node->right_child->type;
    if (!node->opassign_hoisted && !node->multi_save && cg_tuple_eligible(tt)) {
        Node* lhs = node->left_child;
        InlineLocal* il = lhs->kind == ND_LVAR ? cg_inline_local(lhs->offset) : NULL;
        bool inline_record = cg_gvar_inline(lhs) || field_tuple_inline(member_field(lhs));
        bool inline_dest = il || inline_record
            || (lhs->kind == ND_CAPVAR && capture_tuple_inline(cg_cap_for_offset(lhs->offset)))
            || lhs->kind == ND_INDEX
            || (lhs->kind == ND_UNARY && lhs->op.unop == OP_DEREF);
        gen(node->right_child);
        emit_pop("rdi");
        if (!inline_dest && !cg_owned_box(node->right_child)) {
            // 合成代入など型検査で箱詰めされていない経路の安全網:
            // 対象評価より前に箱へ写す
            emit_push("rdi");
            printf("mov rdi, 1\n");
            printf("mov rsi, %d\n", layout_tuple_record_bytes(tt));
            emit_call(new_label(), NULL, 6, "calloc");
            emit_tuple_alloc_count(TUPLE_ALLOC_BOXED_STORE);
            emit_pop("rcx");
            emit_copy_tuple_words("rax", "rcx", tt->count, "rdx");
            printf("mov rdi, rax\n");
        }
        emit_push("rdi");
        gen_addr(lhs);
        emit_pop("rax");
        emit_pop("rdi");
        if (inline_dest) {
            if (il) {
                printf("lea rax, [rbp-%d]\n", il->storage_offset);
                printf("mov [rbp-%d], rax\n", lhs->offset);
            } else if (inline_record) {
                // 最初の代入までは従来どおり NULL。代入時に同じ領域内の成分を指す。
                printf("lea rcx, [rax + %d]\n", layout_word_bytes());
                printf("mov [rax], rcx\n");
                printf("mov rax, rcx\n");
            }
            emit_copy_tuple_words("rax", "rdi", tt->count, "rcx");
            if (cg_owned_box(node->right_child)) {
                emit_push("rax");
                emit_call(new_label(), NULL, 4, "free");
                emit_pop("rax");
            }
            emit_push("rax");
            return;
        }
        if (node->drop_old) {
            emit_push("rdi");
            emit_push("rax");
            printf("mov rdi, [rax]\n");
            if (node->drop_box) {
                emit_call(new_label(), NULL, 4, "free");
            } else {
                emit_free_value_call(lhs->type, node->drop_depth);
            }
            emit_pop("rax");
            emit_pop("rdi");
        }
        printf("mov [rax], rdi\n");
        emit_push("rdi");
        return;
    }
    if (node->left_child->kind == ND_LVAR
            && reg_name_for_offset(node->left_child->offset)) {
        // レジスタ割り当て済みの変数への代入（step 111）: アドレス
        // 経由では書けないため、rax 経路で書いてから push する
        gen_rax_assign(node);
        emit_push("rax");
        return;
    }
    // 評価順は Python に揃える: 右辺を先に評価し、それから対象の
    // アドレス（基底と添え字）を計算する。アドレスを先に計算する
    // 旧順序では、右辺が対象の配列そのものを変更する（append の
    // 伸長で再配置される、変数ごと付け替わる）と、古いアドレスへ
    // 書いて壊れていた（添え字格納の右辺干渉。step 126 の作業中に
    // 発見された既存バグの修正）。
    // 例外は step 87 の複合代入の退避形（opassign_hoisted）: 対象の
    // 基底・添え字の退避代入が対象ノードの子に埋め込まれ、右辺の
    // 読み取りは退避スロット読みで組み直されている。退避はアド
    // レス計算の中で走るため、この形だけはアドレス先行の順序を
    // 保つ（複合代入の評価順そのものは従来どおり）。ただし格納先は
    // そのアドレスを使わず、右辺の評価後に対象の場所を辿り直して
    // 再解決する（reresolve）。読み取りは右辺より前の値、格納は
    // 右辺後の現在のコンテナへ、という複合代入の意味論のため
    // step 164: [int] 要素への格納は、格納直前にその配列の
    // 区間和キャッシュを無効化する。配列先頭はアドレス計算の
    // ついでにスタックへ退避しておく（右辺評価後の現在の配列に
    // 対して無効化するため、再解決形では再解決先の先頭を使う）
    bool rs_need_base = cg_rangesum_active()
        && node->left_child->kind == ND_INDEX
        && cg_array_may_cache(node->left_child->left_child->type);
    bool rs_reresolve = node->opassign_hoisted && node->reresolve
        && (node->reresolve->kind == ND_INDEX
            || node->reresolve->kind == ND_MEMBER);
    bool rs_need_reresolve_base = cg_rangesum_active() && rs_reresolve
        && node->reresolve->kind == ND_INDEX
        && cg_array_may_cache(node->reresolve->left_child->type);
    if (node->opassign_hoisted) {
        gen_addr_base(node->left_child, rs_need_base);
        gen(node->right_child);
        emit_pop("rdi");
        emit_pop("rax");
        if (rs_reresolve) {
            // 格納先の再解決: 上で計算したアドレスは右辺評価の前の
            // 基底で求めたものなので捨て、対象の場所を辿り直して
            // 現在の基底からアドレスを計算し直す。右辺が対象の
            // 配列を伸長・付け替えしていても、更新が現在の配列へ
            // 届く（値を退避するのは、アドレス計算がレジスタを
            // 使うため）
            emit_push("rdi");
            gen_addr_base(node->reresolve, rs_need_reresolve_base);
            emit_pop("rax");
            if (rs_need_reresolve_base) {
                // スタックは [旧先頭, 値, 新先頭, 要素アドレス]
                emit_pop("rcx");
                emit_pop("rdi");
                emit_rangesum_invalidate("rcx", "rax", "rdi");
            } else {
                emit_pop("rdi");
            }
            if (rs_need_base) {
                // 右辺評価前の先頭は捨てる（格納先は再解決済み）
                emit_pop("rcx");
            }
        } else if (rs_need_base) {
            emit_pop("rcx");
            emit_rangesum_invalidate("rcx", "rax", "rdi");
        }
    } else {
        gen(node->right_child);
        gen_addr_base(node->left_child, rs_need_base);
        emit_pop("rax");
        if (rs_need_base) {
            // スタックは [右辺, 配列先頭, 要素アドレス]
            emit_pop("rcx");
            emit_pop("rdi");
            emit_rangesum_invalidate("rcx", "rax", "rdi");
        } else {
            emit_pop("rdi");
        }
    }
    if (node->drop_old) {
        // 要素の上書きドロップ（step 101）: 格納の直前に、上書き
        // される要素の現在の値を解放する。アドレスは右辺の評価後に
        // 計算してあるため、右辺が対象を変更していても現在の値が
        // 読める。右辺は束縛コピー済みで独立しているため、右辺の
        // 評価後に解放しても壊れない。タプル型の場所（step 157）
        // ではタプル用ヘルパで解放する
        emit_push("rdi");
        emit_push("rax");
        printf("mov rdi, [rax]\n");
        if (node->drop_box) {
            emit_call(new_label(), NULL, 4, "free");
        } else {
            emit_free_value_call(node->left_child->type, node->drop_depth);
        }
        emit_pop("rax");
        emit_pop("rdi");
    }
    emit_scalar_store(node->left_child);
    if (node->multi_move) {
        // ムーブ: 移転元を 0 にする。値は rdi に移っているため、
        // 格納の後で消しても競合しない
        emit_zero_move_src(node->right_child);
    }
    emit_push("rdi");
}

static void gen_num(Node* node) {
    if (fits_imm32(node->val)) {
        emit_push_imm(node->val);
        return;
    }
    // push の即値は符号付き 32 ビットまでしか受け付けない。収まらない
    // リテラルは rax に載せてから push する（step 87）
    printf("mov rax, %ld\n", node->val);
    emit_push("rax");
}

static void gen_array(Node* node) {
    // リテラルは評価のたびに新しいヒープブロックを作る。フレーム上の
    // 固定スロットに置くと、同じリテラルを再評価したときに前に作って
    // 保持したはずの配列まで新しい値で化け、関数から返した配列も
    // 呼び出し側の後続の評価で壊れる（step 52 で空リテラルだけ先に
    // ヒープ化されていたのを、step 87 で全リテラルに揃えた。step 82 の
    // fill 複製と同じ「評価ごとに新しい配列」の原則）。
    // ブロックは [cap][len][要素...]（step 65）。cap は要素0の
    // 16バイト手前、len は 8バイト手前で、生成時は cap = len。
    // [char] は要素が1バイトずつ（step 104）
    int es = layout_array_elem_stride(node->type);
    int label = new_label();
    printf("mov rdi, %d\n", layout_array_block_bytes(node->array_len, es));
    emit_call(label, NULL, 6, "malloc");
    printf("mov rcx, %d\n", node->array_len);
    emit_array_header_init("rax", "rcx", "rcx");
    printf("add rax, %d\n", layout_array_header_bytes());
    // 要素の評価の間、先頭ポインタをスタックに退避しておく
    emit_push("rax");
    Node* tail = node->body;
    for (int i = 0; tail; i++) {
        gen(tail);
        emit_pop("rax");
        printf("mov rcx, [rsp]\n");
        if (node->type && node->type->elem && cg_tuple_eligible(node->type->elem)) {
            printf("add rcx, %d\n", layout_array_elem_offset(i, es));
            emit_copy_tuple_words("rcx", "rax", node->type->elem->count, "rdx");
            if (cg_owned_box(tail)) {
                printf("mov rdi, rax\n");
                emit_call(new_label(), NULL, 4, "free");
            }
        } else if (es == 1) {
            printf("mov byte ptr [rcx+%d], al\n", layout_array_elem_offset(i, es));
        } else {
            printf("mov [rcx+%d], rax\n", layout_array_elem_offset(i, es));
        }
        tail = tail->next;
    }
    // 退避した先頭ポインタがそのまま結果になる
}

static void gen_index(Node* node) {
    gen_index_access(node, false, !cg_tuple_eligible(node->type));
    emit_push("rax");
}

// 配列への append（step 65）。新しい長さを push して戻る。
// 評価順序は仕様で固定: 対象スロットのアドレスを1回だけ計算 → 値を
// 評価 → スロットから現在の配列ポインタを読み直す。値を評価する間に
// 同じスロットへ別の append が走っても、読み直しで新しいポインタと
// 長さが見える。容量内なら共有ヘッダの長さを増やすだけで、別名からも
// 伸びが見える。容量超過時は realloc を使わず（動くと別名が宙に浮く）、
// 新しいブロックへコピーして対象スロットにだけ書き戻す。古いブロック
// は解放しない（生成コードは全体にそういう方針）
// レジスタ: rbx = スロットのアドレス、r12 = 追加する値、
// r13 = 配列ポインタ、r14 = 長さ、r15 = 新しい容量（成長時）。
// malloc の呼び出しをまたぐので、全部 callee-saved に置く
static void gen_append(Node* node) {
    // [char] は要素が1バイトずつ（step 104）
    int es = layout_array_elem_stride(node->left_child->type);
    gen_addr(node->left_child);
    gen(node->args);
    emit_pop("rdi");
    emit_pop("rax");
    emit_push("rbx");
    emit_push("r12");
    emit_push("r13");
    emit_push("r14");
    emit_push("r15");
    printf("mov rbx, rax\n");
    printf("mov r12, rdi\n");
    printf("mov r13, [rbx]\n");
    printf("mov r14, [r13-%d]\n", layout_word_bytes());
    // step 164: 長さが変わるため、容量内・成長のどちらの経路でも
    // 先に区間和キャッシュを無効化する（成長時の古いブロックは
    // 別名から見えるため、そのキャッシュもここで落とす）
    if (cg_array_may_cache(node->left_child->type)) {
        emit_rangesum_invalidate("r13", NULL, NULL);
    }
    int label = new_label();
    printf("cmp r14, [r13-%d]\n", 2 * layout_word_bytes());
    printf("jb .Lappend_fast%d\n", label);
    printf("mov r15, [r13-%d]\n", 2 * layout_word_bytes());
    printf("add r15, r15\n");
    printf("cmp r15, 8\n");
    printf("jae .Lappend_cap%d\n", label);
    printf("mov r15, 8\n");
    printf(".Lappend_cap%d:\n", label);
    printf("mov rdi, r15\n");
    if (es != 1) {
        printf("imul rdi, %d\n", es);
    }
    printf("add rdi, %d\n", layout_array_header_bytes());
    emit_call(new_label(), NULL, 6, "malloc");
    emit_array_header_init("rax", "r15", "r14");
    if (es > layout_word_bytes()) {
        // インラインタプル要素: バイトオフセットで全ワードを写す
        printf("xor rcx, rcx\n");
        printf("mov rsi, r14\n");
        printf("imul rsi, %d\n", es);
        printf(".Lappend_copy%d:\n", label);
        printf("cmp rcx, rsi\n");
        printf("jae .Lappend_copied%d\n", label);
        for (int j = 0; j < es; j += layout_word_bytes()) {
            printf("mov rdx, [r13+rcx+%d]\n", j);
            printf("mov [rax+rcx+%d], rdx\n", layout_array_header_bytes() + j);
        }
        printf("add rcx, %d\n", es);
        printf("jmp .Lappend_copy%d\n", label);
        printf(".Lappend_copied%d:\n", label);
        printf("mov rdx, r14\n");
        printf("imul rdx, %d\n", es);
        printf("lea rdx, [rax+rdx+%d]\n", layout_array_header_bytes());
        emit_copy_tuple_words("rdx", "r12", es / layout_word_bytes(), "rcx");
    } else {
    printf("xor rcx, rcx\n");
    printf(".Lappend_copy%d:\n", label);
    printf("cmp rcx, r14\n");
    printf("jae .Lappend_copied%d\n", label);
    if (es == 1) {
        printf("movzx rdx, byte ptr [r13+rcx]\n");
        printf("mov byte ptr [rax+rcx+%d], dl\n", layout_array_header_bytes());
    } else {
        printf("mov rdx, [r13+rcx*%d]\n", es);
        printf("mov [rax+rcx*%d+%d], rdx\n", es, layout_array_header_bytes());
    }
    printf("inc rcx\n");
    printf("jmp .Lappend_copy%d\n", label);
    printf(".Lappend_copied%d:\n", label);
    if (es == 1) {
        printf("mov byte ptr [rax+r14+%d], r12b\n", layout_array_header_bytes());
    } else {
        printf("mov [rax+r14*%d+%d], r12\n", es, layout_array_header_bytes());
    }
    }
    printf("inc r14\n");
    printf("mov [rax+%d], r14\n", layout_array_len_offset());
    printf("add rax, %d\n", layout_array_header_bytes());
    printf("mov [rbx], rax\n");
    if (node->append_free_old) {
        // 成長で要らなくなった古いブロックだけを解放する（step 101。
        // 浅い解放: 要素は新しいブロックへ移し済みで、所有も移って
        // いる）。r13 は古いブロックの要素0の位置
        printf("lea rdi, [r13-%d]\n", layout_array_header_bytes());
        emit_call(new_label(), NULL, 4, "free");
    }
    printf("jmp .Lappend_done%d\n", label);
    printf(".Lappend_fast%d:\n", label);
    if (es > layout_word_bytes()) {
        printf("mov rdx, r14\n");
        printf("imul rdx, %d\n", es);
        printf("lea rdx, [r13+rdx]\n");
        emit_copy_tuple_words("rdx", "r12", es / layout_word_bytes(), "rcx");
    } else if (es == 1) {
        printf("mov byte ptr [r13+r14], r12b\n");
    } else {
        printf("mov [r13+r14*%d], r12\n", es);
    }
    printf("inc r14\n");
    printf("mov [r13-%d], r14\n", layout_word_bytes());
    printf(".Lappend_done%d:\n", label);
    if (node->args->type && cg_tuple_eligible(node->args->type) && cg_owned_box(node->args)) {
        printf("mov rdi, r12\n");
        emit_call(new_label(), NULL, 4, "free");
    }
    printf("mov rax, r14\n");
    emit_pop("r15");
    emit_pop("r14");
    emit_pop("r13");
    emit_pop("r12");
    emit_pop("rbx");
    emit_push("rax");
}

static void gen_len(Node* node) {
    gen(node->left_child);
    emit_pop("rax");
    printf("mov rax, [rax-%d]\n", layout_word_bytes());
    emit_push("rax");
}

// step 164: 番兵化の対象構造を表す記述子。型からバイト列を作り、
// ランタイムヘルパ __rt_spell_rs_disable が辿る。
//   'I'          … [int] そのもの（ヘッダへ番兵を打つ）
//   'A' 子       … 配列の各要素へ子を適用
//   'T' n (off 子)* … タプル/クラスの固定オフセット成分へ子を適用
//   'D' 子       … アドレスの先へ子を適用
//   '.'          … 対象なし
typedef struct RsDesc {
    int label;
    unsigned char* bytes;
    int len;
    struct RsDesc* next;
} RsDesc;
static RsDesc* cg_rs_descs;
static int cg_rs_desc_count;
static unsigned char* cg_rs_buf;
static int cg_rs_buf_len;
static int cg_rs_buf_cap;
static void cg_rs_put(int b) {
    if (cg_rs_buf_len == cg_rs_buf_cap) {
        cg_rs_buf_cap = cg_rs_buf_cap ? cg_rs_buf_cap * 2 : 64;
        cg_rs_buf = realloc(cg_rs_buf, (size_t)cg_rs_buf_cap);
    }
    cg_rs_buf[cg_rs_buf_len++] = (unsigned char)b;
}
static bool cg_rs_contains_rec(Type* t, Class** seen, int nseen) {
    if (!t) return false;
    switch (t->kind) {
        case TY_ARRAY:
            if (!t->elem) return false;
            if (t->elem->kind == TY_INT || t->elem->kind == TY_UNKNOWN
                    || t->elem->kind == TY_VAR) return true;
            return cg_rs_contains_rec(t->elem, seen, nseen);
        case TY_TUPLE:
            for (int i = 0; i < t->count; i++) {
                if (cg_rs_contains_rec(t->elems[i], seen, nseen)) return true;
            }
            return false;
        case TY_CLASS: {
            if (!t->klass) return false;
            for (int i = 0; i < nseen; i++) {
                if (seen[i] == t->klass) return false;
            }
            if (nseen >= 16) return false;
            seen[nseen] = t->klass;
            for (Field* f = t->klass->fields; f; f = f->next) {
                if (cg_rs_contains_rec(f->type, seen, nseen + 1)) return true;
            }
            return false;
        }
        case TY_ADDR:
            return cg_rs_contains_rec(t->elem, seen, nseen);
        default:
            return false;
    }
}
static void cg_rs_build_rec(Type* t, Class** seen, int nseen) {
    if (!t || !cg_rs_contains_rec(t, seen, nseen)) {
        cg_rs_put('.');
        return;
    }
    switch (t->kind) {
        case TY_ARRAY:
            if (t->elem->kind == TY_INT || t->elem->kind == TY_UNKNOWN
                    || t->elem->kind == TY_VAR) {
                cg_rs_put('I');
            } else {
                cg_rs_put('A');
                cg_rs_build_rec(t->elem, seen, nseen);
            }
            return;
        case TY_TUPLE: {
            int at = cg_rs_buf_len;
            cg_rs_put('T');
            cg_rs_put(0);
            int n = 0;
            for (int i = 0; i < t->count; i++) {
                if (!cg_rs_contains_rec(t->elems[i], seen, nseen)) continue;
                cg_rs_put(i);
                cg_rs_build_rec(t->elems[i], seen, nseen);
                n++;
            }
            cg_rs_buf[at + 1] = (unsigned char)n;
            return;
        }
        case TY_CLASS: {
            seen[nseen] = t->klass;
            int at = cg_rs_buf_len;
            cg_rs_put('T');
            cg_rs_put(0);
            int n = 0;
            for (Field* f = t->klass->fields; f; f = f->next) {
                if (!cg_rs_contains_rec(f->type, seen, nseen + 1)) continue;
                cg_rs_put(f->offset / layout_word_bytes());
                cg_rs_build_rec(f->type, seen, nseen + 1);
                n++;
            }
            cg_rs_buf[at + 1] = (unsigned char)n;
            return;
        }
        case TY_ADDR:
            cg_rs_put('D');
            cg_rs_build_rec(t->elem, seen, nseen);
            return;
        default:
            cg_rs_put('.');
            return;
    }
}
static int cg_rs_desc_label(Type* t) {
    cg_rs_buf_len = 0;
    Class* seen[16];
    cg_rs_build_rec(t, seen, 0);
    RsDesc* d = calloc(1, sizeof(RsDesc));
    d->label = ++cg_rs_desc_count;
    d->len = cg_rs_buf_len;
    d->bytes = malloc((size_t)d->len);
    memcpy(d->bytes, cg_rs_buf, (size_t)d->len);
    d->next = cg_rs_descs;
    cg_rs_descs = d;
    return d->label;
}
static void emit_rs_descs() {
    if (!cg_rs_descs) return;
    printf(".data\n");
    for (RsDesc* d = cg_rs_descs; d; d = d->next) {
        printf("__spell_rs_desc_%d:\n", d->label);
        printf(".byte ");
        for (int i = 0; i < d->len; i++) {
            if (i) printf(", ");
            printf("%d", d->bytes[i]);
        }
        printf("\n");
    }
}

// キャッシュ付き区間和（step 164）。評価順はメソッド呼び出しと
// 同じくレシーバ → 範囲の端の順。実体はランタイムヘルパ
// __rt_spell_rangesum（正規化・キャッシュ構築・差分）に任せる
static void gen_rangesum(Node* node) {
    if (node->val >= 3) {
        // 番兵化形（型不明への逃避）。区間和を使わないプログラム
        // では素通しして従来の生成と一致させる
        if (!cg_rangesum_active()) {
            if (node->val == 4) {
                gen_addr(node->left_child);
            } else {
                gen(node->left_child);
            }
            return;
        }
        int label = cg_rs_desc_label(node->aux_type);
        gen(node->left_child);
        emit_pop("rdi");
        printf("lea rsi, [rip + __spell_rs_desc_%d]\n", label);
        if (node->val == 3) {
            emit_push("rdi");
        }
        emit_call(new_label(), NULL, 21, "__rt_spell_rs_disable");
        if (node->val == 4) {
            gen_addr(node->left_child);
        } else {
            emit_pop("rax");
            emit_push("rax");
        }
        return;
    }
    gen(node->left_child);
    if (node->val == 2) {
        // Range 値の形: lo / hi / incl フィールドを読む
        gen(node->args);
        emit_pop("rax");
        printf("mov rsi, [rax]\n");
        printf("mov rdx, [rax+%d]\n", layout_word_bytes());
        printf("mov rcx, [rax+%d]\n", 2 * layout_word_bytes());
        emit_pop("rdi");
    } else {
        gen(node->args);
        gen(node->right_child);
        emit_pop("rdx");
        emit_pop("rsi");
        emit_pop("rdi");
        printf("mov rcx, %ld\n", node->val);
    }
    emit_call(new_label(), NULL, 19, "__rt_spell_rangesum");
    emit_push("rax");
}

// 分解代入の配列長チェック（step 156）: 長さが期待する個数と
// 合わなければ実行時エラーにする。値は配列そのもの（文として
// 使われるため捨てられる）
static void gen_unpack_len(Node* node) {
    gen(node->left_child);
    emit_pop("rax");
    cg_used_unpack_error = 1;
    printf("cmp qword ptr [rax-%d], %ld\n", layout_word_bytes(), node->val);
    if (spell_debug_mode) {
        // debug モード（step 142）: 地点スタブ経由で位置を運ぶ
        printf("jne __spell_dbgerr%d\n", new_dbg_site_unpack(node));
    } else {
        printf("jne __rt_spell_unpack_error\n");
    }
    emit_push("rax");
}

// [fill; n] の fill の型が配列の場合の生成（step 82 でリテラル形に
// 限り導入し、step 96 で fill の型が配列なら常に、へ拡大）。fill を
// 1回だけ評価し、各スロットへは __rt_spell_copy_array で構造の複製
// を入れる。`[[-1; w]; h]` のようなグリッド構築で行同士が同じ配列を
// 共有すると、書き込みが全行へ伝播して静かに壊れる。step 96 の値
// セマンティクス（束縛ではディープコピー）により、変数や呼び出し
// 結果の fill でも各スロットは独立になる
static void gen_newarray_fresh(Node* node) {
    int es = layout_array_elem_stride(node->type);
    // 複製は fill の型で振り分ける（emit_copy_array_typed_call）。
    // fill の値そのもののブロックは常時複製し、内側は型の構造に
    // 従って再帰的に複製する
    emit_push("rbx");
    emit_push("r12");
    emit_push("r13");
    emit_push("r14");
    gen(node->left_child);
    gen(node->right_child);
    emit_pop("rax");
    // 負の長さは空配列として扱う（そのまま確保サイズの計算へ入れると
    // ヘッダの書き込みが確保領域を超えるため。step 82 で追加）
    int clamp_label = new_label();
    printf("cmp rax, 0\n");
    printf("jge .Lend%d\n", clamp_label);
    printf("mov rax, 0\n");
    printf(".Lend%d:\n", clamp_label);
    emit_push("rax");
    if (es == layout_word_bytes()) {
        printf("add rax, %d\n", layout_array_header_bytes() / layout_word_bytes());
        printf("imul rax, %d\n", es);
    } else {
        printf("imul rax, %d\n", es);
        printf("add rax, %d\n", layout_array_header_bytes());
    }
    printf("mov rdi, rax\n");
    int label = new_label();
    emit_call(label, NULL, 6, "malloc");
    emit_pop("r12");
    // ブロックは [cap][len][要素...]（step 65）。生成時は cap = len
    emit_array_header_init("rax", "r12", "r12");
    emit_pop("rbx");
    printf("add rax, %d\n", layout_array_header_bytes());
    printf("mov r13, rax\n");
    printf("mov r14, rax\n");
    label = new_label();
    printf(".Lbegin%d:\n", label);
    printf("cmp r12, 0\n");
    printf("jle .Lend%d\n", label);
    printf("mov rdi, rbx\n");
    emit_copy_array_typed_call(node->left_child->type);
    printf("mov [r13], rax\n");
    printf("add r13, %d\n", es);
    printf("sub r12, 1\n");
    printf("jmp .Lbegin%d\n", label);
    printf(".Lend%d:\n", label);
    printf("mov rax, r14\n");
    emit_pop("r14");
    emit_pop("r13");
    emit_pop("r12");
    emit_pop("rbx");
    emit_push("rax");
}

// [fill; n] の fill の型がタプルの場合の生成（step 157）。
// gen_newarray_fresh と同じ作法で、fill を1回だけ評価し、各
// スロットへはタプル用ヘルパで複製を入れる（同じレコードを全
// スロットで共有すると値セマンティクスに反するため）
static void gen_newarray_tuple(Node* node) {
    int es = layout_array_elem_stride(node->type);
    emit_push("rbx");
    emit_push("r12");
    emit_push("r13");
    emit_push("r14");
    gen(node->left_child);
    gen(node->right_child);
    emit_pop("rax");
    int clamp_label = new_label();
    printf("cmp rax, 0\n");
    printf("jge .Lend%d\n", clamp_label);
    printf("mov rax, 0\n");
    printf(".Lend%d:\n", clamp_label);
    emit_push("rax");
    if (es == layout_word_bytes()) {
        printf("add rax, %d\n", layout_array_header_bytes() / layout_word_bytes());
        printf("imul rax, %d\n", es);
    } else {
        printf("imul rax, %d\n", es);
        printf("add rax, %d\n", layout_array_header_bytes());
    }
    printf("mov rdi, rax\n");
    int label = new_label();
    emit_call(label, NULL, 6, "malloc");
    emit_pop("r12");
    emit_array_header_init("rax", "r12", "r12");
    emit_pop("rbx");
    printf("add rax, %d\n", layout_array_header_bytes());
    printf("mov r13, rax\n");
    printf("mov r14, rax\n");
    label = new_label();
    printf(".Lbegin%d:\n", label);
    printf("cmp r12, 0\n");
    printf("jle .Lend%d\n", label);
    if (cg_tuple_eligible(node->left_child->type)) {
        emit_copy_tuple_words("r13", "rbx", node->left_child->type->count, "rax");
    } else {
        printf("mov rdi, rbx\n");
        emit_copy_tuple_call(node->left_child->type, TUPLE_ALLOC_FILL_COPY);
        printf("mov [r13], rax\n");
    }
    printf("add r13, %d\n", es);
    printf("sub r12, 1\n");
    printf("jmp .Lbegin%d\n", label);
    printf(".Lend%d:\n", label);
    if (cg_tuple_eligible(node->left_child->type) && cg_owned_box(node->left_child)) {
        printf("mov rdi, rbx\n");
        emit_call(new_label(), NULL, 4, "free");
    }
    printf("mov rax, r14\n");
    emit_pop("r14");
    emit_pop("r13");
    emit_pop("r12");
    emit_pop("rbx");
    emit_push("rax");
}

static void gen_newarray(Node* node) {
    if (node->left_child->type && node->left_child->type->kind == TY_ARRAY) {
        gen_newarray_fresh(node);
        return;
    }
    if (node->left_child->type && node->left_child->type->kind == TY_TUPLE) {
        gen_newarray_tuple(node);
        return;
    }
    // [char] は要素が1バイトずつ（step 104）
    int es = layout_array_elem_stride(node->type);
    int label = new_label();
    gen(node->left_child);
    gen(node->right_child);
    emit_pop("rax");
    // 負の長さは空配列として扱う（gen_newarray_fresh と同じ。step 82）
    printf("cmp rax, 0\n");
    printf("jge .Lend%d\n", label);
    printf("mov rax, 0\n");
    printf(".Lend%d:\n", label);
    label = new_label();
    emit_push("rax");
    if (es == 1) {
        printf("add rax, %d\n", layout_array_header_bytes());
    } else if (es == layout_word_bytes()) {
        printf("add rax, %d\n", layout_array_header_bytes() / layout_word_bytes());
        printf("imul rax, %d\n", es);
    } else {
        printf("imul rax, %d\n", es);
        printf("add rax, %d\n", layout_array_header_bytes());
    }
    printf("mov rdi, rax\n");
    printf("mov rdi, rax\n");
    emit_call(label, NULL, 6, "malloc");
    emit_pop("rcx");
    // ブロックは [cap][len][要素...]（step 65）。生成時は cap = len
    emit_array_header_init("rax", "rcx", "rcx");
    emit_pop("rsi");
    printf("add rax, %d\n", layout_array_header_bytes());
    emit_push("rax");
    label = new_label();
    printf("mov rdx, rax\n");
    printf(".Lbegin%d:\n", label);
    printf("cmp rcx, 0\n");
    printf("je .Lend%d\n", label);
    if (es == 1) {
        printf("mov byte ptr [rdx], sil\n");
        printf("add rdx, 1\n");
    } else {
        printf("mov [rdx], rsi\n");
        printf("add rdx, %d\n", es);
    }
    printf("sub rcx, 1\n");
    printf("jmp .Lbegin%d\n", label);
    printf(".Lend%d:\n", label);
}

// ---- 呼び出しの引数（step 61） ----
//
// 引数を評価して arg_regs[offset..] へ入れる。評価順は従来どおり左から右。
// レジスタへ書くのは全引数の評価が終わってから（従来の pop_args と同じ
// 時点）なので、後の引数の評価が前の引数を壊すことはない。ただし:
//  - 全引数がリーフ（即値に収まるリテラル・単純なローカル/グローバル
//    読み）なら副作用もスタック操作も無いので、直接レジスタへ mov する
//  - 引数が 1 個だけなら rax 経由で渡す（push / pop の往復を省く）
//  - それ以外は最後の引数だけ rax に残し、残りを従来どおり push する
static bool arg_is_leaf(Node* arg) {
    // 番兵化の包み（step 164）は、区間和を使わないプログラムでは
    // 素通しなので葉の判定も中身で見る
    if (arg->kind == ND_RANGESUM && arg->val == 3
            && !cg_rangesum_active()) {
        return arg_is_leaf(arg->left_child);
    }
    if (arg->kind == ND_NUM) {
        return fits_imm32(arg->val);
    }
    // last-use ムーブの引数（step 102）は、読み取りの直後に
    // スロットを 0 にする必要があるため、葉の近道は使わない
    if (arg->move_read) {
        return false;
    }
    // step 125: エスケープ位置の引数読みは、読み取りの直後に
    // 所有フラグを落とす必要があるため、葉の近道は使わない
    if (arg->gen_clear_off) {
        return false;
    }
    return arg->kind == ND_LVAR || arg->kind == ND_GVAR;
}

static void emit_leaf_to_reg(Node* arg, char* reg) {
    if (arg->kind == ND_RANGESUM && arg->val == 3) {
        emit_leaf_to_reg(arg->left_child, reg);
    } else if (arg->kind == ND_NUM) {
        printf("mov %s, %ld\n", reg, arg->val);
    } else if (arg->kind == ND_LVAR) {
        emit_mov_reg_from_var(reg, arg->offset);
        if (lvar_is_rw_param(arg)) {
            // rw 引数（step 106）: 値そのものを渡す場面では
            // 呼び出し側のスロットを辿って読む
            printf("mov %s, [%s]\n", reg, reg);
        }
    } else {
        emit_mov_reg_from_gvar(reg, arg->len, arg->name);
    }
}

// 最終引数の評価後、通常関数の入口で独立コピーを作る場合だけ
// 呼び出し側の複写を省く。先行引数のスナップショットは維持する。
static Node* forward_final_tuple_arg(Node* arg, Function* callee, int index) {
    if (!callee || callee->klass || callee->is_lambda || index >= callee->nparams
            || (callee->len == 4 && memcmp(callee->name, "main", 4) == 0)
            || callee->param_borrow[index] != BORROW_NONE
            || arg->kind != ND_TCOPY || !arg->temp_offset
            || !cg_tuple_eligible(arg->type)) {
        return arg;
    }
    Node* source = arg->left_child;
    Type* param = callee->param_types[index];
    if (!cg_tuple_eligible(param) || param->count != arg->type->count
            || source->kind != ND_LVAR || source->move_read || source->gen_clear_off
            || !cg_inline_local(source->offset)) {
        return arg;
    }
    return source;
}

static void gen_call_args(Node* args, int n, int offset, Function* callee) {
    if (n == 0) {
        return;
    }
    bool all_leaf = true;
    for (Node* a = args; a; a = a->next) {
        if (!arg_is_leaf(a)) {
            all_leaf = false;
            break;
        }
    }
    if (all_leaf) {
        int i = 0;
        for (Node* a = args; a; a = a->next) {
            emit_leaf_to_reg(a, arg_regs[offset + i]);
            i++;
        }
        return;
    }
    if (n == 1) {
        gen_rax(forward_final_tuple_arg(args, callee, offset));
        printf("mov %s, rax\n", arg_regs[offset]);
        return;
    }
    Node* last = args;
    while (last->next) {
        last = last->next;
    }
    for (Node* a = args; a != last; a = a->next) {
        gen(a);
    }
    gen_rax(forward_final_tuple_arg(last, callee, offset + n - 1));
    pop_args(n - 1, offset);
    printf("mov %s, rax\n", arg_regs[offset + n - 1]);
}

// __init__ の本体が「self.<フィールド> = 引数かリテラル」という代入文
// だけからなるか。構築地点では calloc の直後に引数がレジスタへ揃うので、
// その形なら __init__ を呼ばずに代入文をそのまま書き込める。少しでも
// 違う形（条件分岐・呼び出しを含む右辺・他オブジェクトへの代入など）
// なら false を返し、従来どおり __init__ を呼ぶ（保守的な判定）
// ponytail: 対象は引数とリテラルだけ。引数への単純な演算まで広げるなら
// 評価用レジスタの割り当てが要るので、実測で必要になってから
static bool init_is_trivial(Function* init, int nargs) {
    if (!init) {
        return false;
    }
    // 借用引数を持つ __init__（step 106）はインライン化しない。
    // 引数レジスタの値の意味が通常と違い（rw はアドレス、ro は
    // コピー無しでフィールドへ渡る）、本体の検査済み経路に任せる
    for (int i = 0; i < init->nparams && i < 6; i++) {
        if (init->param_borrow[i] != BORROW_NONE) {
            return false;
        }
    }
    for (Node* st = init->body; st; st = st->next) {
        if (st->kind != ND_ASSIGN) {
            return false;
        }
        if ((st->left_child->type && cg_tuple_eligible(st->left_child->type))
                || (st->right_child->type && cg_tuple_eligible(st->right_child->type))) {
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
            // 引数 p（self が 0）の置き場所はレイアウト層の引数スロット
            int p = layout_param_index(rhs->offset);
            if (1 <= p && p <= nargs) {
                continue;
            }
        }
        return false;
    }
    return true;
}

// 自明な __init__ の代入文を、rdi の指す実体へそのまま書き込む。
// 引数 p は arg_regs[p] にある（self が rdi のため 1 つずれる）。
// 代入文の順序も、同じフィールドへの再代入の上書きも、呼び出し時
// と同じになる
static void gen_construct_stores(Node* node) {
    for (Node* st = node->func->body; st; st = st->next) {
        Node* rhs = st->right_child;
        int foff = st->left_child->offset;
        if (rhs->kind == ND_LVAR) {
            printf("mov [rdi + %d], %s\n", foff, arg_regs[layout_param_index(rhs->offset)]);
        } else if (fits_imm32(rhs->val)) {
            printf("mov qword ptr [rdi + %d], %ld\n", foff, rhs->val);
        } else {
            gen_rax_num(rhs);
            printf("mov [rdi + %d], rax\n", foff);
        }
    }
}

static void gen_construct(Node* node) {
    int args_cnt = 0;
    for (Node* arg = node->args; arg; arg = arg->next) {
        args_cnt++;
    }
    if (args_cnt > 5) {
        error_plain("`__init__`に渡せる引数は5個までですが、%d個が指定されています", args_cnt);
    }
    bool inlined = init_is_trivial(node->func, args_cnt);
    // step 131: 全引数が葉（arg_is_leaf: 副作用のない単純な読み
    // 取りだけ。last-use ムーブや所有フラグ落としを伴う読みは
    // 除外される）なら、引数の評価を確保の後へ回し、通常呼び出し
    // （gen_call_args）と同じ要領で arg_regs[1..] へ直接置く。
    // 葉の読み取りは calloc やゼロ埋めを跨いでも観測できる順序が
    // 変わらず、各引数は従来どおり1回だけ読まれる。それ以外は
    // 従来どおり先に push モデルで評価する
    bool staged = true;
    for (Node* arg = node->args; arg; arg = arg->next) {
        if (!arg_is_leaf(arg)) {
            staged = false;
            break;
        }
    }
    if (!staged) {
        for (Node* arg = node->args; arg; arg = arg->next) {
            gen(arg);
        }
    }
    if (node->view_off) {
        // ビュー構築（step 119）: Dict の一時キー射影が作る、フレーム
        // 上の一時スロット領域への構築。実体はどこにも保存されず、
        // 探査（__probe_view__）の中だけで読まれる。型検査が
        // __init__ の自明さと __hash__ / __eq__ の純粋さを検証済みの
        // 構築にだけ付ける印で、ここでも自明でなければ内部エラーに
        // する（__init__ をフレーム上の実体に対して呼ぶことはしない）
        if (!inlined) {
            error_plain("内部エラー: ビュー構築の対象が自明な__init__ではありません");
        }
        printf("lea rdi, [rbp-%d]\n", node->view_off);
        if (staged) {
            gen_call_args(node->args, args_cnt, 1, NULL);
        } else {
            pop_args(args_cnt, 1);
        }
        // ヒープ構築（calloc）と同じ初期状態にするため、全
        // フィールドを先にゼロで埋める。__init__ が代入しない
        // フィールドは 0 のままになる
        for (Field* f = node->klass->fields; f; f = f->next) {
            printf("mov qword ptr [rdi + %d], 0\n", f->offset);
        }
        gen_construct_stores(node);
        emit_push("rdi");
        return;
    }
    int size = layout_class_instance_bytes(node->klass);
    int label = new_label();
    printf("mov rdi, 1\n");
    printf("mov rsi, %d\n", size);
    emit_call(label, NULL, 6, "calloc");
    printf("mov rdi, rax\n");
    if (staged) {
        gen_call_args(node->args, args_cnt, 1, NULL);
    } else {
        pop_args(args_cnt, 1);
    }
    if (inlined) {
        // calloc のゼロ埋めの上に __init__ の代入文をそのまま書き込む
        gen_construct_stores(node);
    }
    emit_push("rdi");
    if (node->func && !inlined) {
        emit_call_func(new_label(), node->func);
    }
}

// 組み込みプリミティブ（step 59）の呼び出し先ラベル。利用者や libc の
// シンボルと衝突しないよう `__rt_spell_` を付ける
static char* builtin_rt_name(int builtin) {
    switch (builtin) {
        case BUILTIN_ARGC: return "__rt_spell_argc";
        case BUILTIN_ARGV_CHARS: return "__rt_spell_argv_chars";
        case BUILTIN_READ_FILE_CHARS: return "__rt_spell_read_file_chars";
        case BUILTIN_IO_OK: return "__rt_spell_io_ok";
        case BUILTIN_WRITE_FILE_CHARS: return "__rt_spell_write_file_chars";
        case BUILTIN_STDERR_CHARS: return "__rt_spell_stderr_chars";
        case BUILTIN_EXIT: return "__rt_spell_exit";
        case BUILTIN_READ_STDIN_CHARS: return "__rt_spell_read_stdin_chars";
        case BUILTIN_INT_TO_STR: return "__rt_spell_int_to_str";
        case BUILTIN_PRINT_INT: return "__rt_spell_print_int";
        case BUILTIN_PRINT_STR: return "__rt_spell_print_str";
        case BUILTIN_CHAR_ARRAY_EQ: return "__rt_spell_char_array_eq";
        case BUILTIN_INT_ARRAY_EQ: return "__rt_spell_int_array_eq";
        case BUILTIN_INT_ARRAY_COUNT: return "__rt_spell_int_array_count";
        case BUILTIN_INT_ARRAY_MAX: return "__rt_spell_int_array_max";
        case BUILTIN_INT_ARRAY_SUM: return "__rt_spell_int_array_sum";
        case BUILTIN_INT_ARRAY_SLICE: return "__rt_spell_int_array_slice";
        case BUILTIN_STR_FIND: return "__rt_spell_str_find";
        case BUILTIN_STR_LT: return "__rt_spell_str_lt";
        case BUILTIN_STR_UPPER: return "__rt_spell_str_upper";
    }
    return NULL;
}

// step 173: インライン対象タプルを返す呼び出しの直後に、戻りレジスタ群
// （rax, rdx, rcx, r8）を呼び出し側の一時領域（node->temp_offset）へ
// 書き戻し、その先頭アドレスを rax へ入れる。前方参照や未注釈再帰で
// temp_offset==0 のときはヒープ箱へ詰めて従来の 1 ワード表現へ戻す
static void emit_receive_inline_tuple_return(Node* node, Type* ret) {
    if (!cg_tuple_eligible(ret)) {
        return;
    }
    static const char* ret_regs[4] = { "rax", "rdx", "rcx", "r8" };
    int cnt = ret->count;
    if (node->temp_offset) {
        for (int i = 0; i < cnt; i++) {
            printf("mov [rbp-%d], %s\n", node->temp_offset - i * layout_word_bytes(), ret_regs[i]);
        }
        printf("lea rax, [rbp-%d]\n", node->temp_offset);
        return;
    }
    for (int i = cnt - 1; i >= 0; i--) {
        emit_push(ret_regs[i]);
    }
    printf("mov rdi, 1\n");
    printf("mov rsi, %d\n", layout_tuple_record_bytes(ret));
    emit_call(new_label(), NULL, 6, "calloc");
    emit_tuple_alloc_count(TUPLE_ALLOC_BOUNDARY_BOX);
    for (int i = 0; i < cnt; i++) {
        emit_pop("rcx");
        printf("mov [rax + %d], rcx\n", i * layout_word_bytes());
    }
}

static int checked_funcall_arg_count(Node* node) {
    int args_cnt = 0;
    for (Node* a = node->args; a; a = a->next) {
        args_cnt++;
    }
    if (args_cnt > 6) {
        error_plain("関数に渡せる引数は6個までですが、%d個が指定されています", args_cnt);
    }
    return args_cnt;
}

// 解決済みの直接呼び出しを出し、戻りレジスタをそのまま残す。
static void emit_direct_funcall(Node* node, int label, int args_cnt) {
    gen_call_args(node->args, args_cnt, 0, node->func);
    emit_call_func(label, node->func);
}

static void emit_str_literal_ref(int id) {
    cg_used_str_lits[id] = true;
    printf("lea rax, [rip + __spell_lit_%d]\n", id);
}

static void gen_funcall(Node* node) {
    if (node->debug_call && !spell_debug_mode) {
        // submit モードの debug() が式の位置に現れた場合（step 142）。
        // 引数は評価せず、ダミーの 0 を値として残す。文の位置では
        // gen_discard が先に捌くため、ここへ来るのは式の位置だけ
        printf("mov rax, 0\n");
        emit_push("rax");
        return;
    }
    if (node->lit_id > 0) {
        // 共有リテラル（step 104）: 構築せず、静的な共有
        // インスタンスへの参照をそのまま返す
        emit_str_literal_ref(node->lit_id);
        emit_push("rax");
        return;
    }
    if (node->klass) {
        gen_construct(node);
        return;
    }
    if (node->builtin) {
        // プリミティブは通常の関数呼び出しと同じ形で、呼び出し先だけ
        // ランタイムヘルパに替える
        int label = new_label();
        int args_cnt = 0;
        for (Node* a = node->args; a; a = a->next) {
            args_cnt++;
        }
        gen_call_args(node->args, args_cnt, 0, NULL);
        char* rt = builtin_rt_name(node->builtin);
        emit_call(label, NULL, (int)strlen(rt), rt);
        emit_push("rax");
        return;
    }
    int label = new_label();
    int args_cnt = checked_funcall_arg_count(node);
    if (node->func) {
        // 型検査で解決済みの関数（step 91）。オーバーロードされていて
        // も、解決先のラベルを出す
        emit_direct_funcall(node, label, args_cnt);
        emit_receive_inline_tuple_return(node, node->func->return_type);
    } else {
        // プログラム内の素の関数なら接頭辞つきラベルへ、そうでなければ
        // libc の外部シンボル（getchar 等）としてそのまま呼ぶ（step 78）
        gen_call_args(node->args, args_cnt, 0, NULL);
        emit_call_mangled(label, NULL, node->len, node->name,
                          is_plain_func_name(node->len, node->name));
        if (node->len == 7 && (!memcmp(node->name, "getchar", 7) || !memcmp(node->name, "putchar", 7))) {
            printf("movsxd rax, eax\n");
        }
    }
    emit_push("rax");
}

// 関数値の組（[0]=コード、[8]=環境ポインタ）をヒープに作って push する
static void gen_funcref(Node* node) {
    printf("mov rdi, %d\n", 2 * layout_word_bytes());
    emit_call(new_label(), NULL, 6, "malloc");
    printf("lea rcx, [rip + ");
    if (node->func) {
        print_func_label_fn(node->func);
    } else if (is_plain_func_name(node->len, node->name)) {
        print_func_label(node->len, node->name);
    } else {
        printf("%.*s", node->len, node->name);
    }
    printf("]\n");
    printf("mov [rax], rcx\n");
    printf("mov qword ptr [rax + %d], 0\n", layout_word_bytes());
    emit_push("rax");
}

// ラムダ式: 組と環境を1つのブロックに確保する（[0]=コード、[8]=環境、
// 環境はブロックの16バイト目から）。捕捉は生成時点の値をコピーする
static int copy_depth(Type* t);

static void gen_lambda(Node* node) {
    if (!node->func) {
        error_internal("ラムダの関数が解決されていません");
    }
    int env_bytes = 0;
    for (Capture* c = node->captures; c; c = c->next) {
        env_bytes += layout_capture_bytes(c->type);
    }
    if (env_bytes == 0 && !node->func->local_def_self_offset) {
        printf("mov rdi, %d\n", 2 * layout_word_bytes());
        emit_call(new_label(), NULL, 6, "malloc");
        printf("lea rcx, [rip + ");
        print_func_label_fn(node->func);
        printf("]\n");
        printf("mov [rax], rcx\n");
        printf("mov qword ptr [rax + %d], 0\n", layout_word_bytes());
        emit_push("rax");
        return;
    }
    printf("mov rdi, %d\n", layout_closure_capture_offset(env_bytes));
    emit_call(new_label(), NULL, 6, "malloc");
    printf("lea rcx, [rip + ");
    print_func_label_fn(node->func);
    printf("]\n");
    printf("mov [rax], rcx\n");
    printf("lea rcx, [rax + %d]\n", layout_closure_capture_offset(0));
    printf("mov [rax + %d], rcx\n", layout_word_bytes());
    for (Capture* c = node->captures; c; c = c->next) {
        if (c->src_is_env) {
            int sboff = c->src_cap ? c->src_cap->env_byte_offset : c->src_offset;
            printf("mov rcx, [rbp-%d]\n", current_env_offset);
            if (capture_tuple_inline(c->src_cap)) {
                printf("lea rcx, [rcx + %d]\n", sboff);
            } else {
                printf("mov rcx, [rcx + %d]\n", sboff);
            }
        } else {
            emit_mov_reg_from_var("rcx", c->src_offset);
            // rw 引数の捕捉（step 106）: スロットには呼び出し側の
            // スロットのアドレスが入っているため、値まで辿る。
            // 捕捉は値コピー（配列はこの後の複製）なので、借用が
            // 環境へ逃げることはない
            if (cg_current_fn && c->src_offset >= layout_param_offset(0)
                    && layout_param_index(c->src_offset) < cg_current_fn->nparams
                    && layout_param_index(c->src_offset) < 6
                    && cg_current_fn->param_borrow[layout_param_index(c->src_offset)] == BORROW_RW) {
                printf("mov rcx, [rcx]\n");
            }
        }
        if (capture_tuple_inline(c)) {
            printf("lea rsi, [rax + %d]\n", layout_closure_capture_offset(c->env_byte_offset));
            emit_copy_tuple_words("rsi", "rcx", c->type->count, "rdx");
            continue;
        }
        if (c->type && c->type->kind == TY_ARRAY) {
            // キャプチャの束縛コピー（step 96）: 配列は値コピーの
            // 中身も独立させる。組のポインタ（rax）は呼び出しの間
            // スタックへ退避する
            emit_push("rax");
            printf("mov rdi, rcx\n");
            emit_copy_array_typed_call(c->type);
            printf("mov rcx, rax\n");
            emit_pop("rax");
        }
        if (c->type && c->type->kind == TY_TUPLE) {
            // タプルの捕捉（step 157）も値コピー: タプル用ヘルパで
            // 複製してから環境へ入れる
            emit_push("rax");
            printf("mov rdi, rcx\n");
            emit_copy_tuple_call(c->type, TUPLE_ALLOC_CAPTURE_COPY);
            printf("mov rcx, rax\n");
            emit_pop("rax");
        }
        printf("mov [rax + %d], rcx\n", layout_closure_capture_offset(c->env_byte_offset));
    }
    // step 125: 捕捉はエスケープ事象。環境を組み立て終えた時点で、
    // 捕捉された保持変数の所有フラグを落とす
    for (GenClear* gc = node->gen_clears; gc; gc = gc->next) {
        printf("mov qword ptr [rbp-%d], 0\n", gc->flag_off);
    }
    emit_push("rax");
}

static void emit_binop_operand(BinOp op, const char* operand, bool flags_only);
static bool fits_imm32(long val);

static bool vcall_int_operand(Node* operand, int nargs) {
    if (!operand || !operand->type || operand->type->kind != TY_INT) {
        return false;
    }
    if (operand->kind == ND_NUM) {
        return true;
    }
    return operand->kind == ND_LVAR && operand->offset > 0
        && operand->offset <= layout_param_area_bytes(nargs)
        && operand->offset % layout_word_bytes() == 0;
}

// 引数は呼び出しと同じ順で全て評価済み。演算側ではそのレジスタを読む。
static bool emit_vcall_int_expr(Function* fn, int nargs) {
    Node* ret = fn->body;
    if (is_entry_symbol(fn->len, fn->name)
            || !fn->return_type || fn->return_type->kind != TY_INT
            || !ret || ret->next || ret->kind != ND_RETURN || nargs != fn->nparams
            || nargs > 2) {
        return false;
    }
    for (int i = 0; i < nargs; i++) {
        if (!fn->param_types[i] || fn->param_types[i]->kind != TY_INT
                || fn->param_borrow[i] != BORROW_NONE) {
            return false;
        }
    }
    Node* expr = ret->left_child;
    if (!expr || expr->kind != ND_BINOP || !expr->type || expr->type->kind != TY_INT
            || !vcall_int_operand(expr->left_child, nargs)
            || !vcall_int_operand(expr->right_child, nargs)) {
        return false;
    }
    switch (expr->op.binop) {
        case OP_ADD: case OP_SUB: case OP_MUL:
        case OP_BITAND: case OP_BITOR: case OP_BITXOR:
            break;
        default:
            return false;
    }
    Node* lhs = expr->left_child;
    Node* rhs = expr->right_child;
    if (lhs->kind == ND_NUM) {
        printf("mov rax, %ld\n", lhs->val);
    } else {
        printf("mov rax, %s\n", arg_regs[layout_param_index(lhs->offset)]);
    }
    char immediate[32];
    const char* operand;
    if (rhs->kind == ND_LVAR) {
        operand = arg_regs[layout_param_index(rhs->offset)];
    } else if (fits_imm32(rhs->val)) {
        snprintf(immediate, sizeof(immediate), "%ld", rhs->val);
        operand = immediate;
    } else {
        printf("mov rcx, %ld\n", rhs->val);
        operand = "rcx";
    }
    emit_binop_operand(expr->op.binop, operand, false);
    return true;
}

// 値経由の呼び出し: 組からコードと環境を取り、環境は r10 で渡す
static void gen_vcall(Node* node) {
    Function* target = node->vcall_target;
    if (!target) {
        gen(node->left_child);
    }
    // 関数値経由で用意した引数と戻り値の規約をそのまま使う。
    int args_cnt = checked_funcall_arg_count(node);
    gen_call_args(node->args, args_cnt, 0, NULL);
    if (target) {
        if (!emit_vcall_int_expr(target, args_cnt)) {
            if (target->is_lambda) {
                printf("xor r10d, r10d\n");
            }
            emit_call_func(new_label(), target);
        }
    } else {
        emit_pop("rax");
        printf("mov r11, [rax]\n");
        printf("mov r10, [rax + 8]\n");
        emit_call_reg(new_label());
    }
    emit_receive_inline_tuple_return(node, cg_call_ret_type(node));
    emit_push("rax");
}

static void gen_member(Node* node) {
    gen(node->left_child);
    if (node->func) {
        emit_pop("rdi");
        emit_call_func(new_label(), node->func);
        emit_receive_inline_tuple_return(node, node->func->return_type);
        emit_push("rax");
        return;
    }
    emit_pop("rax");
    printf("mov rax, [rax + %d]\n", node->offset);
    emit_push("rax");
}

// 各部品は値と種別の2ワードに加え、符号込み10進表記用に3ワード使う。
// ヘルパは値と種別をデータポインタと長さで上書きする。
enum { FSTR_PART_BYTES = 40 };
static int cg_fstr_zero_lit;

static void gen_fstr(Node* node) {
    int count = node->fstr_parts;
    Node** parts = malloc(sizeof(*parts) * (size_t)count);
    Node* chain = node;
    for (int i = count - 1; i > 0; i--) {
        parts[i] = chain->args;
        chain = chain->left_child;
    }
    parts[0] = chain;

    int bytes = count * FSTR_PART_BYTES;
    emit_sub_rsp(bytes);
    for (int i = 0; i < count; i++) {
        Node* part = parts[i];
        int offset = i * FSTR_PART_BYTES;
        if (part->lit_id > 0) {
            emit_str_literal_ref(part->lit_id);
        } else {
            gen_rax(part->left_child);
        }
        printf("mov [rsp+%d], rax\n", offset);
        printf("mov qword ptr [rsp+%d], %d\n", offset + layout_word_bytes(),
            part->lit_id > 0 ? 0 : -1);
    }
    free(parts);
    printf("mov rdi, rsp\n");
    printf("mov esi, %d\n", count);
    emit_call(new_label(), NULL, 15, "__rt_spell_fstr");
    emit_add_rsp(bytes);
}

static bool name_is(const char* name, int len, const char* expected) {
    return name && (size_t)len == strlen(expected) && !memcmp(name, expected, len);
}

static bool str_method(Function* fn, const char* name) {
    return fn && fn->from_prelude && fn->klass == cg_str_class
        && name_is(fn->name, fn->len, name);
}

// 到達性解析と生成の両方で同じ条件を使う。リテラルの評価は共有
// インスタンスのアドレスを読むだけなので、左右どちらでも省ける。
static Node* char_compare_getitem(Node* node, unsigned char* byte, bool* unequal) {
    if (!cg_char_compare_field || node->kind != ND_MCALL || node->fstr_parts
            || !node->args || node->args->next) {
        return NULL;
    }
    *unequal = str_method(node->func, "__ne__");
    if (!*unequal && !str_method(node->func, "__eq__")) {
        return NULL;
    }
    Node* literal = node->args;
    Node* get = node->left_child;
    if (get->kind == ND_FUNCALL && get->lit_id > 0) {
        literal = get;
        get = node->args;
    }
    if (literal->kind != ND_FUNCALL || literal->lit_id <= 0
            || get->kind != ND_MCALL || !str_method(get->func, "__getitem__")
            || !get->args || get->args->next || get->scope_drops) {
        return NULL;
    }
    char* bytes;
    int len;
    str_lit_get(literal->lit_id, &bytes, &len);
    if (len != 1) {
        return NULL;
    }
    *byte = (unsigned char)bytes[0];
    return get;
}

// step 187: フレームを挟まずに渡せるのは、借用でも所有値でもない
// スカラと、同じクラスの self だけ。型検査後のコピーや解放を含む
// 本体は従来どおり呼ぶ。
static bool wrapper_scalar(Type* t) {
    return t && (t->kind == TY_INT || t->kind == TY_INF || t->kind == TY_CHAR);
}

static bool wrapper_read(Node* n, int param) {
    return n && n->kind == ND_LVAR && n->offset == layout_param_offset(param)
        && !n->move_read && !n->gen_clear_off;
}

static Function* mcall_target(Node* node) {
    Function* fn = node->func;
    if (!fn || !fn->klass || !fn->tc_done || fn->nparams < 1 || fn->nparams > 6
            || !fn->return_type || fn->drop_vars || fn->gen_flags || fn->inline_locals) {
        return fn;
    }
    Node* stmt = fn->body;
    if (stmt && stmt->kind == ND_BLOCK && !stmt->next
            && !stmt->scope_drops && !stmt->drop_frees) {
        stmt = stmt->body;
    }
    if (!stmt || stmt->next || stmt->scope_drops || stmt->drop_frees) {
        return fn;
    }
    bool discard = fn->return_type->kind == TY_VOID;
    Node* call = stmt;
    if (!discard) {
        if (!wrapper_scalar(fn->return_type) || stmt->kind != ND_RETURN
                || stmt->ret_move_offset) {
            return fn;
        }
        call = stmt->left_child;
    }
    if (!call || call->kind != ND_MCALL || call->fstr_parts
            || call->scope_drops || !wrapper_read(call->left_child, 0)) {
        return fn;
    }
    Function* target = call->func;
    if (!target || target == fn || !target->tc_done || target->klass != fn->klass
            || target->nparams != fn->nparams || !target->return_type
            || target->ret_owned || target->ret_boundary_box) {
        return fn;
    }
    Type* ret = target->return_type;
    if (discard ? !(ret->kind == TY_VOID || wrapper_scalar(ret) || ret->kind == TY_CLASS)
                : ret->kind != fn->return_type->kind) {
        return fn;
    }
    if (fn->param_borrow[0] || target->param_borrow[0]) {
        return fn;
    }
    Node* arg = call->args;
    for (int i = 1; i < fn->nparams; i++) {
        if (fn->param_borrow[i] || target->param_borrow[i]
                || !wrapper_scalar(fn->param_types[i]) || !target->param_types[i]
                || fn->param_types[i]->kind != target->param_types[i]->kind
                || !wrapper_read(arg, i)) {
            return fn;
        }
        arg = arg->next;
    }
    return arg ? fn : target;
}

static void gen_mcall(Node* node) {
    if (node->array_repeat_fill) {
        // 既存の充填生成で要素、反復数の順に各1回評価する。
        Node fill = {
            .left_child = node->left_child->body,
            .right_child = node->args,
            .type = node->type,
        };
        gen_newarray(&fill);
        return;
    }
    if (node->fstr_parts) {
        gen_fstr(node);
        emit_push("rax");
        return;
    }
    unsigned char byte;
    bool unequal;
    Node* get = char_compare_getitem(node, &byte, &unequal);
    if (get) {
        gen_index_pair(get->left_child, get->args);
        printf("mov rax, [rax+%d]\n", cg_char_compare_field->offset);
        emit_index_bounds(get, get->args);
        printf("cmp byte ptr [rax+rdi], %u\n", (unsigned)byte);
        printf("%s al\n", unequal ? "setne" : "sete");
        printf("movzx rax, al\n");
        emit_push("rax");
        return;
    }
    gen(node->left_child);
    int args_cnt = 0;
    for (Node* arg = node->args; arg; arg = arg->next) {
        args_cnt++;
    }
    if (args_cnt > 5) {
        error_plain("メソッドに渡せる引数は5個までですが、%d個が指定されています", args_cnt);
    }
    gen_call_args(node->args, args_cnt, 1, NULL);
    emit_pop("rdi");
    if (node->builtin == BUILTIN_INT_ARRAY_SLICE) {
        char* rt = builtin_rt_name(node->builtin);
        emit_call(new_label(), NULL, (int)strlen(rt), rt);
        emit_push("rax");
        return;
    }
    Function* target = mcall_target(node);
    emit_call_func(new_label(), target);
    if (target != node->func && node->func->return_type->kind == TY_VOID) {
        // 末尾まで落ちた void ラッパーと同じ戻りレジスタの値。
        printf("mov rax, 0\n");
    }
    emit_receive_inline_tuple_return(node, node->func ? node->func->return_type : NULL);
    emit_push("rax");
}

// `/` と `%` は Python 式（床除算、剰余は除数と同じ符号）。
// idiv は切り捨て除算なので、剰余が 0 でなく除数と符号が異なるときだけ直す。
// 呼び出し時点のレジスタ: rax = 商、rdx = 剰余、rdi = 除数。
static void emit_divmod_adjust(bool is_mod) {
    int label = new_label();
    printf("test rdx, rdx\n");
    printf("je .Ldivmod%d\n", label);
    printf("mov rcx, rdx\n");
    printf("xor rcx, rdi\n");
    printf("jns .Ldivmod%d\n", label);
    if (is_mod) {
        printf("add rdx, rdi\n");
    } else {
        printf("sub rax, 1\n");
    }
    printf(".Ldivmod%d:\n", label);
}

// ---- rax 経路（step 60） ----
//
// 移行済みのノード種別は、値をスタックではなく rax で受け渡す。
// 不変条件: gen_rax / gen_discard はどの実行経路でもスタック増減ゼロで戻る。
// レジスタ規約: rax = 結果、rcx = 二項演算の右辺の一時置き場。
// rcx は再帰的な生成をまたいで生きていることは決してない（右辺の生成が
// 終わった直後にだけ使い、生成の前に必要な値は push で退避する）。

// 符号付き 32 ビット即値に収まるか（push / mov の符号拡張即値と同じ範囲）
static bool fits_imm32(long val) {
    return val >= INT32_MIN && val <= INT32_MAX;
}

static void gen_rax_num(Node* node) {
    // mov の即値は 64 ビットまで載るので、大きさによらず直接出せる
    printf("mov rax, %ld\n", node->val);
}

// step 125: エスケープ位置の読み取り直後に所有フラグを落とす
static void emit_gen_clear(Node* node) {
    if (node->gen_clear_off) {
        printf("mov qword ptr [rbp-%d], 0\n", node->gen_clear_off);
    }
}

static void gen_rax_var(Node* node) {
    if (node->kind == ND_LVAR) {
        const char* r = reg_name_for_offset(node->offset);
        if (r && !lvar_is_rw_param(node)) {
            // レジスタ割り当て済みの変数（step 111）: 値はレジスタにある
            printf("mov rax, %s\n", r);
            if (node->move_read) {
                emit_zero_move_src(node);
            }
            emit_gen_clear(node);
            return;
        }
        printf("mov rax, [rbp-%d]\n", node->offset);
        if (lvar_is_rw_param(node)) {
            // rw 引数（step 106）: スロットの値は呼び出し側の
            // スロットのアドレスなので、もう一段辿る
            printf("mov rax, [rax]\n");
        }
        if (node->move_read) {
            // last-use ムーブ（step 102）: 値を読んだ直後に
            // スロットを 0 にする（所有は受け手へ移った）
            emit_zero_move_src(node);
        }
        emit_gen_clear(node);
        return;
    }
    if (node->kind == ND_GVAR) {
        emit_mov_reg_from_gvar("rax", node->len, node->name);
        if (node->move_read) {
            emit_zero_move_src(node);
        }
        emit_gen_clear(node);
        return;
    }
    // ND_CAPVAR: フレームに退避済みの環境ポインタ経由で読む
    Capture* cap = cg_cap_for_offset(node->offset);
    int boff = cap ? cap->env_byte_offset : node->offset;
    printf("mov rax, [rbp-%d]\n", current_env_offset);
    if (capture_tuple_inline(cap)) {
        if (boff != 0) {
            printf("add rax, %d\n", boff);
        }
        return;
    }
    printf("mov rax, [rax + %d]\n", boff);
}

// __rt_spell_copy_array の深さ引数: 配列の入れ子段数 - 1
static int copy_depth(Type* t) {
    int depth = 0;
    for (; t && t->kind == TY_ARRAY; t = t->elem) {
        depth++;
    }
    return depth > 0 ? depth - 1 : 0;
}

// 配列の決定的解放 Drop（step 101）: rdi に入っている配列
// （要素0の位置。0 なら何もしない）を深さ depth で解放する
// 呼び出しを出す。深さの規約は束縛コピーと同じ（段数 - 1）
static void emit_free_array_call(int depth) {
    printf("mov rsi, %d\n", depth);
    emit_call(new_label(), NULL, 21, "__rt_spell_free_array");
    cg_used_free_array = 1;
}

// ---- step 125: クラスインスタンスの解放 ----
// クラスごとの解放ヘルパ __rt_spell_free_<Class> への呼び出し。
// 使われたクラスを集めておき、エピローグでヘルパ本体を出す
typedef struct FreeInstClass FreeInstClass;
struct FreeInstClass {
    Class* klass;
    FreeInstClass* next;
};
static FreeInstClass* cg_free_inst_classes;

static void emit_free_inst_call(Class* klass) {
    bool found = false;
    for (FreeInstClass* f = cg_free_inst_classes; f; f = f->next) {
        if (f->klass == klass) {
            found = true;
            break;
        }
    }
    if (!found) {
        FreeInstClass* f = calloc(1, sizeof(FreeInstClass));
        f->klass = klass;
        f->next = cg_free_inst_classes;
        cg_free_inst_classes = f;
    }
    // 宛先は自前のランタイムヘルパ（非可変長）なので AL は出さない
    bool adjusted = emit_call_pre(false);
    printf("call __rt_spell_free_");
    print_klass_label(klass);
    printf("\n");
    emit_call_post(adjusted);
}

// ---- step 157: タプルのコピー・解放ヘルパ ----
// タプル型ごとに __rt_spell_copy_tuple_N / __rt_spell_free_tuple_N
// を出す。使われた型を登録しておき、エピローグで本体を出す
// （free_inst と同じ作法）。入れ子のタプル要素型は、本体の生成中
// に呼び出しを出すことで推移的に登録される
typedef struct TupleHelper TupleHelper;
struct TupleHelper {
    Type* type;
    int id;
    bool copy_emitted;
    bool free_emitted;
    TupleHelper* next;
};
static TupleHelper* cg_tuple_helpers;
static int cg_tuple_helper_count;

static int tuple_helper_id(Type* t) {
    for (TupleHelper* h = cg_tuple_helpers; h; h = h->next) {
        if (type_strict_equals(h->type, t)) {
            return h->id;
        }
    }
    TupleHelper* h = calloc(1, sizeof(TupleHelper));
    h->type = t;
    h->id = cg_tuple_helper_count++;
    h->next = cg_tuple_helpers;
    cg_tuple_helpers = h;
    return h->id;
}

// rdi のタプル値を複製するヘルパへの呼び出し（結果は rax）
static void emit_copy_tuple_call(Type* t, int category) {
    int id = tuple_helper_id(t);
    emit_tuple_copy_category(category);
    bool adjusted = emit_call_pre(false);
    printf("call __rt_spell_copy_tuple_%d\n", id);
    emit_call_post(adjusted);
    // 分類は1回の複製だけに効かせる。分類指定のない将来の経路が
    // 直前の分類を引き継がず other_copy に落ちるようにする
    emit_tuple_copy_category(TUPLE_ALLOC_OTHER_COPY);
}

// rdi のタプル値を解放するヘルパへの呼び出し
static void emit_free_tuple_call(Type* t) {
    int id = tuple_helper_id(t);
    bool adjusted = emit_call_pre(false);
    printf("call __rt_spell_free_tuple_%d\n", id);
    emit_call_post(adjusted);
}

// ---- step 157 修正: 要素の連鎖にタプルを含む配列のコピー・解放 ----
// __rt_spell_copy_array / __rt_spell_free_array は深さ（スカラ）しか
// 受けないため、要素がタプル（またはタプルを含む配列）の配列は、
// 深さ 0 として扱われてレコードが共有され、ドロップでも解放され
// なかった。タプルは値型なので、配列の家族と同じく再帰的に複製・
// 解放する。そのための型ごとのヘルパ __rt_spell_copy_atuple_N /
// __rt_spell_free_atuple_N を、タプル用ヘルパと同じ作法で出す
typedef struct ArrayHelper ArrayHelper;
struct ArrayHelper {
    Type* type;
    int id;
    bool copy_emitted;
    bool free_emitted;
    ArrayHelper* next;
};
static ArrayHelper* cg_array_helpers;
static int cg_array_helper_count;

// 配列型の要素連鎖にタプルが現れるか（[T]、[[T]] など。T はタプル）
static bool array_type_has_tuple(Type* t) {
    for (; t && t->kind == TY_ARRAY; t = t->elem) {
        if (t->elem && t->elem->kind == TY_TUPLE) {
            return true;
        }
    }
    return false;
}

static int array_helper_id(Type* t) {
    for (ArrayHelper* h = cg_array_helpers; h; h = h->next) {
        if (type_strict_equals(h->type, t)) {
            return h->id;
        }
    }
    ArrayHelper* h = calloc(1, sizeof(ArrayHelper));
    h->type = t;
    h->id = cg_array_helper_count++;
    h->next = cg_array_helpers;
    cg_array_helpers = h;
    return h->id;
}

// rdi の配列値（要素連鎖にタプルを含む型）の複製ヘルパへの呼び出し
static void emit_copy_atuple_call(Type* t) {
    int id = array_helper_id(t);
    bool adjusted = emit_call_pre(false);
    printf("call __rt_spell_copy_atuple_%d\n", id);
    emit_call_post(adjusted);
}

// rdi の配列値（要素連鎖にタプルを含む型）の解放ヘルパへの呼び出し
static void emit_free_atuple_call(Type* t) {
    int id = array_helper_id(t);
    bool adjusted = emit_call_pre(false);
    printf("call __rt_spell_free_atuple_%d\n", id);
    emit_call_post(adjusted);
}

// rdi に入っている配列値（型 t）の構造複製の呼び出し。要素連鎖に
// タプルを含む型は型ごとのヘルパ、それ以外は従来の深さ規約の
// __rt_spell_copy_array（生成形は従来と同一）
static void emit_copy_array_typed_call(Type* t) {
    if (t && t->kind == TY_ARRAY && array_type_has_tuple(t)) {
        emit_copy_atuple_call(t);
    } else {
        printf("mov rsi, %d\n", copy_depth(t));
        printf("mov rdx, %d\n", type_leaf_is_char(t));
        emit_call(new_label(), NULL, 21, "__rt_spell_copy_array");
        cg_used_copy_array = 1;
    }
}

// 値の解放呼び出し: タプル型ならタプル用ヘルパ、要素連鎖にタプルを
// 含む配列なら配列用ヘルパ、それ以外は従来の配列解放（深さ
// depth）。ドロップの各地点は、解放する値の型を持っているため、
// ここで振り分ける
static void emit_free_value_call(Type* t, int depth) {
    if (t && t->kind == TY_TUPLE) {
        emit_free_tuple_call(t);
    } else if (t && t->kind == TY_ARRAY && array_type_has_tuple(t)) {
        emit_free_atuple_call(t);
    } else {
        emit_free_array_call(depth);
    }
}

// rdi に入っているインスタンスを、所有フラグ（flag_off、0 は
// フラグ無し＝無条件）を見て解放する呼び出しを出す
static void emit_free_inst_flagged(int flag_off, Class* klass) {
    if (!flag_off) {
        emit_free_inst_call(klass);
        return;
    }
    int skip = new_label();
    printf("cmp qword ptr [rbp-%d], 1\n", flag_off);
    printf("jne .L%d\n", skip);
    emit_free_inst_call(klass);
    printf(".L%d:\n", skip);
}

// DropVar 1件のインスタンス解放。flag_off があれば所有フラグが
// 立っている場合だけ解放する。clear なら解放後にフラグと
// スロットを 0 にする（スコープ終了ドロップ用）
static void emit_drop_instance(DropVar* dv, bool clear) {
    if (dv->flag_off) {
        int skip = new_label();
        printf("cmp qword ptr [rbp-%d], 1\n", dv->flag_off);
        printf("jne .L%d\n", skip);
        emit_mov_reg_from_var("rdi", dv->offset);
        emit_free_inst_call(dv->type->klass);
        if (clear) {
            printf("mov qword ptr [rbp-%d], 0\n", dv->flag_off);
            emit_zero_var(dv->offset);
        }
        printf(".L%d:\n", skip);
    } else {
        emit_mov_reg_from_var("rdi", dv->offset);
        emit_free_inst_call(dv->type->klass);
        if (clear) {
            emit_zero_var(dv->offset);
        }
    }
}

// 関数終了時のドロップ: fn のドロップ対象スロットを全て解放する。
// 呼び出し側が戻り値の退避（push / pop）を担当する
static void emit_exit_drops(Function* fn) {
    for (DropVar* dv = fn->drop_vars; dv; dv = dv->next) {
        if (dv->type && dv->type->kind == TY_CLASS) {
            emit_drop_instance(dv, false);
        } else {
            emit_mov_reg_from_var("rdi", dv->offset);
            emit_free_value_call(dv->type, copy_depth(dv->type));
        }
    }
}

// ---- ブロックスコープの解放（step 102） ----
// codegen 中に有効なスコープ（scope_drops を持つ部分木）の積み重ね。
// 部分木の生成に入るときに積み、出るときに取り除いて解放を出す。
// break / continue / return は、その時点で有効なスコープのうち
// 対象より内側のものを解放してから飛ぶ
typedef struct CgScope CgScope;
struct CgScope {
    DropVar* drops;
    CgScope* next;
};
static CgScope* cg_scopes = NULL;
static int cg_scope_depth = 0;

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
// （終了時ドロップが後から同じスロットを見ても二重解放しない）
static void emit_drop_var(DropVar* dv) {
    if (dv->type && dv->type->kind == TY_CLASS) {
        emit_drop_instance(dv, true);
        return;
    }
    emit_mov_reg_from_var("rdi", dv->offset);
    emit_free_value_call(dv->type, copy_depth(dv->type));
    emit_zero_var(dv->offset);
}

// 深さ depth より上にあるスコープを内側から順に解放する。
// 積み重ね自体は変えない（break の後に続く文の生成でも、
// スコープはまだ有効なものとして扱うため）
static void emit_scopes_above(int depth) {
    int d = cg_scope_depth;
    for (CgScope* s = cg_scopes; s && d > depth; s = s->next, d--) {
        for (DropVar* dv = s->drops; dv; dv = dv->next) {
            emit_drop_var(dv);
        }
    }
}

// 最も内側のスコープを取り除き、その変数を解放する
static void cg_scope_pop_emit() {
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

// 束縛コピー（step 96）: 子の値を rax で評価し、配列の構造複製に
// 置き換える。深さは型検査が付けた静的な型から決める
static void gen_rax_copy(Node* node) {
    gen_rax(node->left_child);
    printf("mov rdi, rax\n");
    emit_copy_array_typed_call(node->type);
}

// rbx のレコードから r12 のゼロ初期化済みレコードへ転送する。
// コピー元はスロットを辿り、コピー先は自分の子領域を指す。
static void emit_copy_tuple_components(Type* type, int dst, bool deep) {
    for (int i = 0; i < type->count; i++) {
        Type* elem = type->elems[i];
        int slot = layout_tuple_component_offset(i);
        if (elem->kind == TY_TUPLE) {
            int child = dst + layout_tuple_payload_offset(type, i);
            int absent = new_label();
            printf("mov rax, [rbx + %d]\n", slot);
            printf("test rax, rax\n");
            printf("je .L%d\n", absent);
            printf("lea rcx, [r12 + %d]\n", child);
            printf("mov [r12 + %d], rcx\n", dst + slot);
            if (cg_tuple_eligible(elem)) {
                emit_copy_tuple_words("rcx", "rax", elem->count, "rdx");
            } else {
                emit_push("rbx");
                printf("mov rbx, rax\n");
                emit_copy_tuple_components(elem, child, deep);
                emit_pop("rbx");
            }
            printf(".L%d:\n", absent);
        } else {
            if (deep && elem->kind == TY_ARRAY) {
                printf("mov rdi, [rbx + %d]\n", slot);
                emit_copy_array_typed_call(elem);
            } else {
                printf("mov rax, [rbx + %d]\n", slot);
            }
            printf("mov [r12 + %d], rax\n", dst + slot);
        }
    }
}

// スタック先頭にあるレコードへ左から格納する。子リテラルは
// 親の領域で直接構築し、場所からのコピーもそこへ書き込む。
static void gen_tuple_components(Node* node, int base) {
    Type* type = node->type;
    int i = 0;
    for (Node* e = node->args; e; e = e->next, i++) {
        int slot = base + layout_tuple_component_offset(i);
        Type* elem = type->elems[i];
        if (elem->kind != TY_TUPLE) {
            gen_rax(e);
            printf("mov rcx, [rsp]\n");
            printf("mov [rcx + %d], rax\n", slot);
            continue;
        }

        int payload = layout_tuple_payload_offset(type, i);
        if (e->kind == ND_TUPLE) {
            gen_tuple_components(e, base + payload);
            printf("mov rcx, [rsp]\n");
            printf("lea rax, [rcx + %d]\n", base + payload);
            printf("mov [rcx + %d], rax\n", slot);
            continue;
        }

        bool scalar = cg_tuple_eligible(elem);
        // 束縛コピーは親の領域で行う。未注釈のスカラコピーだけは
        // 箱を返す既存経路に従う。
        bool direct_copy = e->kind == ND_TCOPY && (!scalar || e->temp_offset);
        Node* source = direct_copy ? e->left_child : e;
        gen_rax(source);
        bool boxed = cg_owned_box(source) || (!scalar && !direct_copy);
        int absent = -1;
        if (!scalar || (boxed && !direct_copy)) {
            absent = new_label();
            printf("test rax, rax\n");
            printf("je .L%d\n", absent);
        }
        printf("mov rcx, [rsp]\n");
        printf("lea rdx, [rcx + %d]\n", base + payload);
        printf("mov [rcx + %d], rdx\n", slot);
        if (scalar) {
            emit_copy_tuple_words("rdx", "rax", elem->count, "rcx");
        } else {
            emit_push("rbx");
            emit_push("r12");
            printf("mov rbx, rax\n");
            printf("mov r12, rdx\n");
            emit_copy_tuple_components(elem, 0, direct_copy);
            if (boxed) {
                printf("mov rax, rbx\n");
            }
            emit_pop("r12");
            emit_pop("rbx");
        }
        if (boxed) {
            // 所有成分は移転済みなので、元の外箱だけを解放する。
            printf("mov rdi, rax\n");
            emit_call(new_label(), NULL, 4, "free");
        }
        if (absent >= 0) {
            printf(".L%d:\n", absent);
        }
    }
}

static void gen_rax_tuple(Node* node) {
    if (cg_tuple_eligible(node->type) && node->temp_offset) {
        printf("lea rax, [rbp-%d]\n", node->temp_offset);
    } else {
        printf("mov rdi, 1\n");
        printf("mov rsi, %d\n", layout_tuple_record_bytes(node->type));
        emit_call(new_label(), NULL, 6, "calloc");
        emit_tuple_alloc_count(TUPLE_ALLOC_LITERAL);
    }
    emit_push("rax");
    gen_tuple_components(node, 0);
    emit_pop("rax");
}

// 定数添え字の成分を読む。子タプルのスロットは親の領域内を指す。
static void gen_rax_tindex(Node* node) {
    gen_rax(node->left_child);
    printf("mov rax, [rax + %d]\n", layout_tuple_component_offset((int)node->val));
}

// タプルの束縛コピー（step 157）: 子の値を rax で評価し、タプル用
// ヘルパでスロットごとの複製に置き換える
static void gen_rax_tcopy(Node* node) {
    gen_rax(node->left_child);
    if (cg_tuple_eligible(node->type) && node->temp_offset) {
        printf("lea rcx, [rbp-%d]\n", node->temp_offset);
        emit_copy_tuple_words("rcx", "rax", node->type->count, "rdx");
        if (cg_owned_box(node->left_child)) {
            emit_push("rcx");
            printf("mov rdi, rax\n");
            emit_call(new_label(), NULL, 4, "free");
            emit_pop("rcx");
        }
        printf("mov rax, rcx\n");
        return;
    }
    printf("mov rdi, rax\n");
    emit_copy_tuple_call(node->type, TUPLE_ALLOC_INDEPENDENT_COPY);
}

static void gen_rax_tbox(Node* node) {
    if (cg_owned_box(node->left_child)) {
        gen_rax(node->left_child);
        return;
    }
    gen_rax(node->left_child);
    emit_push("rax");
    printf("mov rdi, 1\n");
    printf("mov rsi, %d\n", layout_tuple_record_bytes(node->type));
    emit_call(new_label(), NULL, 6, "calloc");
    emit_tuple_alloc_count((int)node->val);
    emit_pop("rcx");
    emit_copy_tuple_words("rax", "rcx", node->type->count, "rdx");
}

// スカラーの min / max（step 100）: 引数を左から1回ずつ評価して
// 一時スロット（offset = 現在値、次のスロット = 候補）に受け、畳み
// 込む。値の選択は分岐でなく cmov で行い、配列は作らない。
// ネイティブ経路（int・アドレス・関数値・型不明）は cmp + cmovl /
// cmovg で直接選ぶ。クラス経路は解決済みの `__lt__`（node->func）を
// 呼び、その bool 結果で cmov により選ぶ: min は「候補 < 現在値」
// （__lt__(候補, 現在値)）、max は「現在値 < 候補」（__lt__(現在値,
// 候補)）のときに候補へ切り替える
static void gen_rax_minmax(Node* node) {
    int cur = node->offset;
    int tmp = layout_next_frame_offset(node->offset);
    Node* arg = node->args;
    gen_rax(arg);
    printf("mov [rbp-%d], rax\n", cur);
    for (arg = arg->next; arg; arg = arg->next) {
        gen_rax(arg);
        printf("mov [rbp-%d], rax\n", tmp);
        if (node->func) {
            if (node->val) {
                printf("mov rdi, [rbp-%d]\n", tmp);
                printf("mov rsi, [rbp-%d]\n", cur);
            } else {
                printf("mov rdi, [rbp-%d]\n", cur);
                printf("mov rsi, [rbp-%d]\n", tmp);
            }
            emit_call_func(new_label(), node->func);
            printf("test rax, rax\n");
            printf("mov rax, [rbp-%d]\n", cur);
            printf("cmovne rax, [rbp-%d]\n", tmp);
            printf("mov [rbp-%d], rax\n", cur);
        } else if (cg_tuple_eligible(node->type)) {
            int take = new_label();
            int done = new_label();
            printf("mov rax, [rbp-%d]\n", cur);
            printf("mov rcx, [rbp-%d]\n", tmp);
            for (int i = 0; i < node->type->count; i++) {
                int next = new_label();
                printf("mov rdx, [rcx + %d]\n", i * layout_word_bytes());
                printf("cmp rdx, [rax + %d]\n", i * layout_word_bytes());
                printf(node->val ? "jl .L%d\n" : "jg .L%d\n", take);
                printf(node->val ? "jg .L%d\n" : "jl .L%d\n", done);
                printf(".L%d:\n", next);
            }
            printf("jmp .L%d\n", done);
            printf(".L%d:\n", take);
            printf("mov rax, rcx\n");
            printf("mov [rbp-%d], rax\n", cur);
            printf(".L%d:\n", done);
        } else {
            printf("mov rax, [rbp-%d]\n", cur);
            printf("mov rcx, [rbp-%d]\n", tmp);
            printf("cmp rcx, rax\n");
            printf(node->val ? "  cmovl rax, rcx\n" : "  cmovg rax, rcx\n");
            printf("mov [rbp-%d], rax\n", cur);
        }
    }
    printf("mov rax, [rbp-%d]\n", cur);
}

static void gen_rax_assign(Node* node) {
    Node* left = node->left_child;
    if (node->right_child->type && cg_tuple_eligible(node->right_child->type)) {
        gen_assign(node);
        emit_pop("rax");
        return;
    }
    // rw 引数への代入（step 106）は、呼び出し側のスロットへの
    // 間接ストアになるため、近道を使わず汎用路（gen_addr 経由）へ
    if (left->kind == ND_LVAR && !lvar_is_rw_param(left)) {
        // 単純なローカル代入: アドレスは rbp からの定数オフセットで副作用が
        // ないため、右辺を rax で評価してそのままストアできる
        gen_rax(node->right_child);
        if (node->drop_old) {
            // 付け替えドロップ（step 101）: 格納の直前に、スロットの
            // 現在の値を解放する。右辺は評価済みで rax にあり、
            // 束縛コピーで独立しているため解放と競合しない。
            // タプル型（step 157）ではタプル用ヘルパで解放する
            emit_push("rax");
            emit_mov_reg_from_var("rdi", left->offset);
            if (node->drop_box) {
                emit_call(new_label(), NULL, 4, "free");
            } else {
                emit_free_value_call(left->type, node->drop_depth);
            }
            emit_pop("rax");
        }
        if (node->gen_old) {
            // インスタンスの付け替えドロップ（step 125）: 右辺を
            // 評価し終えてから旧い生成を解放する（x = x + d の
            // 自己参照でも旧値が評価中は生きている）
            emit_push("rax");
            emit_mov_reg_from_var("rdi", left->offset);
            emit_free_inst_flagged(node->gen_flag_off,
                node->left_child->type->klass);
            emit_pop("rax");
        }
        emit_mov_var_from_reg(left->offset, "rax");
        if (node->gen_flag_off) {
            printf("mov qword ptr [rbp-%d], %d\n", node->gen_flag_off,
                node->gen_arm == 1 ? 1 : 0);
        }
        if (node->multi_move) {
            // ムーブ: 所有が移ったので、移転元（一時置き場・
            // 退避スロット・変数）を 0 にする
            emit_zero_move_src(node->right_child);
        }
        return;
    }
    if (left->kind == ND_GVAR) {
        // グローバルのアドレスも同様に副作用がない
        gen_rax(node->right_child);
        if (node->drop_old) {
            // 付け替えドロップ（step 101）。グローバルの初期値は
            // .bss の 0 で、解放ヘルパは何もしない。昇格した
            // グローバル（step 113）では現在の値をレジスタから
            // 読む（.bss 側は古い値のままなので読んではいけない）。
            // タプル型（step 157）ではタプル用ヘルパで解放する
            emit_push("rax");
            emit_mov_reg_from_gvar("rdi", left->len, left->name);
            emit_free_value_call(left->type, node->drop_depth);
            emit_pop("rax");
        }
        if (node->gen_old) {
            // インスタンスの付け替えドロップ（step 125）。
            // 所有フラグはアクセス関数のフレームにある
            emit_push("rax");
            emit_mov_reg_from_gvar("rdi", left->len, left->name);
            emit_free_inst_flagged(node->gen_flag_off,
                node->left_child->type->klass);
            emit_pop("rax");
        }
        emit_mov_gvar_from_reg(left->len, left->name, "rax");
        if (node->gen_flag_off) {
            printf("mov qword ptr [rbp-%d], %d\n", node->gen_flag_off,
                node->gen_arm == 1 ? 1 : 0);
        }
        if (node->multi_move) {
            // ムーブ: 移転元を 0 にする
            emit_zero_move_src(node->right_child);
        }
        return;
    }
    // 複雑な左辺（メンバ・添字・捕捉変数など）は従来の push 経路のまま。
    // 評価順は gen_assign 側で Python に揃えてある（右辺が先）
    // ponytail: 複雑な左辺の rax 化は次ステップ送り
    gen_assign(node);
    emit_pop("rax");
}

// 同じ個数の成分ワードを同じレジスタで返す ABI の直接呼び出し。
static bool can_forward_tuple_return(Node* call, Type* fn_ret) {
    if (!call || call->kind != ND_FUNCALL || !call->func || call->debug_call
            || !call->temp_offset || !cg_tuple_eligible(fn_ret) || cg_owned_box(call)) {
        return false;
    }
    Type* ret = cg_call_ret_type(call);
    return cg_tuple_eligible(ret) && ret->count == fn_ret->count;
}

static void emit_comparison_value(const char* cc) {
    printf("set%s al\n", cc);
    printf("movzb rax, al\n");
}

static void gen_rax_return(Node* node, const char* comparison_flags) {
    // エピローグを出すと stack_depth は戻り経路の値（1）になるが、
    // 生成はこの後も続く（else 節や、条件付き return の後に続く文）。
    // 生きている経路の深さを保存し、ret を出した後に戻す。関数末尾の
    // 暗黙エピローグ（codegen 末尾）は次関数で再シードされるため
    // 対象外
    int saved_depth = stack_depth;
    Type* fn_ret = cg_current_fn ? cg_current_fn->return_type : NULL;
    bool need_drops = cg_scopes || (cg_current_fn && cg_current_fn->drop_vars);
    Node* value = node->left_child;
    if (!need_drops && !node->ret_move_offset && can_forward_tuple_return(value, fn_ret)) {
        int label = new_label();
        emit_direct_funcall(value, label, checked_funcall_arg_count(value));
        goto epilogue;
    }
    // 値なし return（step 136）は値を評価しない（rax はそのまま。
    // void 関数の呼び出し側は rax を読まない）
    if (comparison_flags) {
        emit_comparison_value(comparison_flags);
    } else if (value) {
        gen_rax(value);
    }
    if (node->ret_move_offset) {
        // 所有移転で返すローカルは、終了時ドロップで解放されない
        // ようスロットを空にしておく（step 101）
        emit_zero_var(node->ret_move_offset);
    }
    if (node->left_child && cg_tuple_eligible(fn_ret)) {
        // step 173: インライン対象タプルは rax, rdx, rcx, r8 の複数
        // レジスタで直接返す。終了時ドロップや一時箱解放がある場合は
        // 解放でレジスタと元の領域が壊れる前に成分ワードをスタックへ
        // 退避してから解放を走らせる
        static const char* ret_regs[4] = { "rax", "rdx", "rcx", "r8" };
        int cnt = fn_ret->count;
        bool need_free = cg_owned_box(node->left_child);
        if (need_free || need_drops) {
            for (int i = cnt - 1; i >= 0; i--) {
                printf("mov rcx, [rax + %d]\n", i * layout_word_bytes());
                emit_push("rcx");
            }
            if (need_free) {
                printf("mov rdi, rax\n");
                emit_call(new_label(), NULL, 4, "free");
            }
            if (need_drops) {
                emit_scopes_above(0);
                if (cg_current_fn && cg_current_fn->drop_vars) {
                    emit_exit_drops(cg_current_fn);
                }
            }
            for (int i = 0; i < cnt; i++) {
                emit_pop(ret_regs[i]);
            }
        } else {
            for (int i = cnt - 1; i >= 0; i--) {
                printf("mov %s, [rax + %d]\n", ret_regs[i], i * layout_word_bytes());
            }
        }
    } else if (need_drops) {
        // 終了時ドロップ（step 101）とブロック終了ドロップ
        // （step 102）: 戻り値を退避してから、有効なスコープの
        // 変数を内側から順に解放し、関数のドロップ対象スロットを
        // 全て解放する
        emit_push("rax");
        emit_scopes_above(0);
        if (cg_current_fn && cg_current_fn->drop_vars) {
            emit_exit_drops(cg_current_fn);
        }
        emit_pop("rax");
    }
epilogue:
    emit_restore_regs();
    emit_mov_rsp_rbp();
    emit_pop("rbp");
    printf("ret\n");
    stack_depth = saved_depth;
}

// 分岐の本体がブロックでない単文で、スコープの解放を持つ場合の
// 生成（step 102）。ブロックの場合は gen_rax_block / gen_discard が
// 自分で面倒を見る。値は rax に残すため、解放は退避して行う
static void gen_rax_branch(Node* child) {
    if (!child->scope_drops || child->kind == ND_BLOCK) {
        gen_rax(child);
        return;
    }
    cg_scope_push(child->scope_drops);
    gen_rax(child);
    emit_push("rax");
    cg_scope_pop_emit();
    emit_pop("rax");
}

static void gen_cond_jump(Node* node, bool when_true, const char* target, int label);
static const char* reusable_return_comparison(Node* cond, Node* ret);
static bool stmt_ends_path(Node* node, bool include_loop_exits);

// 空ブロックは入ってきた rax をそのまま値として残す。
static bool branch_keeps_rax(Node* node) {
    if (!node || node->kind != ND_BLOCK) {
        return false;
    }
    Node* tail = node->body;
    if (!tail) {
        return true;
    }
    while (tail->next) {
        tail = tail->next;
    }
    return branch_keeps_rax(tail);
}

// 同じスロットを読むリーフと同じ値の定数だけを照合する。
static bool same_stable_leaf(Node* a, Node* b) {
    if (a->kind != b->kind || a->move_read || b->move_read
            || a->gen_clear_off || b->gen_clear_off) {
        return false;
    }
    switch (a->kind) {
        case ND_LVAR: return a->offset == b->offset;
        case ND_GVAR: return a->len == b->len && memcmp(a->name, b->name, a->len) == 0;
        case ND_NUM: return a->val == b->val;
        default: return false;
    }
}

// 比較直後に単純な代入へ進む場合、比較で検査したアドレスを使う。
// 配列・添え字・比較相手・右辺の評価には呼び出しや書き込みがない。
static bool gen_if_index_store(Node* cond, Node* then, const char* false_target, int label) {
    if (then->scope_drops || then->drop_frees) {
        return false;
    }
    Node* assign = then->kind == ND_BLOCK ? then->body : then;
    if (!assign || (then->kind == ND_BLOCK && assign->next)
            || assign->kind != ND_ASSIGN || assign->scope_drops
            || assign->opassign_hoisted || assign->drop_old || assign->multi_move
            || !arg_is_leaf(assign->right_child) || cond->kind != ND_BINOP) {
        return false;
    }
    const char* cc = comparison_cc(cond->op.binop, false);
    Node* dest = assign->left_child;
    bool index_first = cond->left_child->kind == ND_INDEX;
    Node* read = index_first ? cond->left_child : cond->right_child;
    Node* other = index_first ? cond->right_child : cond->left_child;
    if (!cc || dest->kind != ND_INDEX || read->kind != ND_INDEX
            || !arg_is_leaf(other) || !read->type
            || (read->type->kind != TY_INT && read->type->kind != TY_CHAR)
            || !dest->type || dest->type->kind != read->type->kind
            || !dest->left_child->type || dest->left_child->type->kind != TY_ARRAY
            || !read->left_child->type || read->left_child->type->kind != TY_ARRAY
            || read->idx_trusted != dest->idx_trusted
            || !same_stable_leaf(read->left_child, dest->left_child)
            || !same_stable_leaf(read->right_child, dest->right_child)) {
        return false;
    }
    int stride = layout_array_elem_stride(read->left_child->type);
    if (stride != layout_array_elem_stride(dest->left_child->type)) {
        return false;
    }
    // リーフだけの添え字計算は rsi を壊さない。
    if (!index_first) {
        emit_leaf_to_reg(other, "rsi");
    }
    gen_index_operands(read, false);
    int scale = emit_index_scale(stride);
    bool invalidate = cg_rangesum_active() && cg_array_may_cache(dest->left_child->type);
    if (invalidate) {
        printf("mov rcx, rax\n");
    }
    printf("lea rax, [rax+rdi*%d]\n", scale);
    const char* elem = "qword ptr [rax]";
    if (stride == 1) {
        printf("movzx rdx, byte ptr [rax]\n");
        elem = "rdx";
    }
    const char* value = index_first ? "rdi" : "rsi";
    if (index_first) {
        emit_leaf_to_reg(other, "rdi");
    }
    printf("cmp %s, %s\n", index_first ? elem : value, index_first ? value : elem);
    printf("j%s .L%s%d\n", cc, false_target, label);
    if (!same_stable_leaf(other, assign->right_child)) {
        emit_leaf_to_reg(assign->right_child, "rdi");
    } else if (!index_first) {
        printf("mov rdi, rsi\n");
    }
    if (invalidate) {
        emit_rangesum_invalidate("rcx", "rax", "rdi");
    }
    emit_scalar_store(dest);
    printf("mov rax, rdi\n");
    return true;
}

static void gen_rax_if(Node* node, bool discard) {
    int label = new_label();
    bool has_false_arm = node->els || !discard;
    bool needs_merge = has_false_arm && !stmt_ends_path(node->then, true);
    const char* false_target = has_false_arm ? "else" : "end";
    bool keep_rax = branch_keeps_rax(node->then) || branch_keeps_rax(node->els);
    bool index_store = !keep_rax && gen_if_index_store(node->cond, node->then, false_target, label);
    if (!index_store) {
        if (keep_rax) {
            gen_rax(node->cond);
            printf("cmp rax, 0\n");
            printf("je .L%s%d\n", false_target, label);
        } else {
            gen_cond_jump(node->cond, false, false_target, label);
        }
        Node* ret = node->then;
        if (ret->kind == ND_BLOCK && !ret->scope_drops && !ret->drop_frees) {
            ret = ret->body;
        }
        const char* cc = keep_rax ? NULL : reusable_return_comparison(node->cond, ret);
        if (cc) {
            gen_rax_return(ret, cc);
        } else {
            gen_rax_branch(node->then);
        }
    }
    if (needs_merge) {
        printf("jmp .Lend%d\n", label);
    }
    if (has_false_arm) {
        printf(".Lelse%d:\n", label);
        if (node->els) {
            gen_rax_branch(node->els);
        } else {
            printf("mov rax, 0\n");
        }
    }
    if (needs_merge || !has_false_arm) {
        printf(".Lend%d:\n", label);
    }
}

static void gen_rax_while(Node* node) {
    int label = new_label();
    // ループへ入る: break / continue の対象として積む（step 137）。
    // scope_depth は、このループより内側のスコープを解放する際の
    // 境界（emit_scopes_above の引数）になる
    CgLoop loop = {0};
    LoopInvariant* plan = loop_invariants;
    for (; plan; plan = plan->next) {
        if (plan->loop == node) {
            gen_binop(plan->mod, false);
            printf("mov [rbp-%d], rax\n", plan->offset);
            break;
        }
    }
    loop.label = label;
    loop.scope_depth = cg_scope_depth;
    loop.next = cg_loops;
    cg_loops = &loop;
    printf(".Lbegin%d:\n", label);
    printf(".Lcont%d:\n", label);
    gen_cond_jump(node->cond, false, "end", label);
    if (plan) {
        loop.invariant_mod = plan->mod;
        loop.invariant_offset = plan->offset;
    }
    if (node->then && node->then->scope_drops && node->then->kind != ND_BLOCK) {
        // 本体がブロックでない単文のスコープ解放（step 102）。
        // ブロックの場合は gen_discard が自分で面倒を見る
        cg_scope_push(node->then->scope_drops);
        gen_discard(node->then);
        cg_scope_pop_emit();
    } else {
        gen_discard(node->then);
    }
    cg_loops = loop.next;
    printf("jmp .Lbegin%d\n", label);
    printf(".Lend%d:\n", label);
    printf("mov rax, 0\n");
}

static void gen_rax_block(Node* node) {
    Node* tail = node->body;
    if (!tail) {
        // 空ブロックの値は従来どおり「その時点の rax」（push rax していた）
        return;
    }
    cg_scope_push(node->scope_drops);
    while (tail->next) {
        gen_discard(tail);
        tail = tail->next;
    }
    gen_rax(tail);
    if (node->drop_frees || node->scope_drops) {
        // 複数代入の事後解放（step 101 残件）とブロック終了ドロップ
        // （step 102）: ブロックの値は rax にある最後の束縛の値
        // なので、退避してから解放を生成する
        emit_push("rax");
        for (Node* f = node->drop_frees; f; f = f->next) {
            gen_discard(f);
        }
        if (node->scope_drops) {
            cg_scope_pop_emit();
        }
        emit_pop("rax");
    }
}

// このバックエンドのワード比較に対応する x86 条件コード。
static const char* comparison_cc(BinOp op, bool when_true) {
    switch (op) {
        case OP_EQ: return when_true ? "e" : "ne";
        case OP_NE: return when_true ? "ne" : "e";
        case OP_LT: return when_true ? "l" : "ge";
        case OP_LE: return when_true ? "le" : "g";
        default: return NULL;
    }
}

// 除算・剰余以外の二項演算を `op rax, <operand>` の形で出す。
// operand は即値・ローカルのメモリ参照・rcx のいずれかで、
// 読み取りは左辺の評価が終わった後に行われる（従来の評価順と同じ）
static void emit_binop_operand(BinOp op, const char* operand, bool flags_only) {
    switch (op) {
        case OP_ADD:
            printf("add rax, %s\n", operand);
            break;
        case OP_SUB:
            printf("sub rax, %s\n", operand);
            break;
        case OP_MUL:
            printf("imul rax, %s\n", operand);
            break;
        case OP_BITAND:
            printf("and rax, %s\n", operand);
            break;
        case OP_BITOR:
            printf("or rax, %s\n", operand);
            break;
        case OP_BITXOR:
            printf("xor rax, %s\n", operand);
            break;
        case OP_EQ:
        case OP_NE:
        case OP_LT:
        case OP_LE:
            printf("cmp rax, %s\n", operand);
            if (!flags_only) {
                emit_comparison_value(comparison_cc(op, true));
            }
            break;
        default:
            error_internal("二項演算の処理で想定外の演算子を検出しました");
            break;
    }
}

// 二項演算の右辺が「単純なメンバー読み」か（step 131）。ベースが
// 副作用のない単純な変数読みで、フィールド読み自体も素の読みの
// ときだけ、ベースを rcx に取って [rcx + off] を被演算子にできる。
// 少しでも違う形（メソッド値の読み・rw 借用越しのベース・
// last-use ムーブや所有フラグ落としを伴う読み・複雑なベース）は
// false を返し、従来の一般形に落とす
static bool binop_member_operand_ok(Node* right) {
    if (right->func || right->move_read || right->gen_clear_off) {
        return false;
    }
    Node* base = right->left_child;
    if (!base || base->move_read || base->gen_clear_off) {
        return false;
    }
    if (base->kind == ND_LVAR) {
        return !lvar_is_rw_param(base);
    }
    return base->kind == ND_GVAR;
}

// 同じ場所から読む副作用のない整数オペランドだけを照合する。
static bool same_comparison_operand(Node* a, Node* b) {
    if (a->kind != b->kind || !a->type || !b->type ||
        a->type->kind != TY_INT || b->type->kind != TY_INT ||
        a->move_read || b->move_read || a->gen_clear_off || b->gen_clear_off) {
        return false;
    }
    switch (a->kind) {
        case ND_NUM:
            return a->val == b->val;
        case ND_LVAR:
            return a->offset == b->offset && !lvar_is_rw_param(a) && !lvar_is_rw_param(b);
        case ND_MEMBER:
            return a->offset == b->offset &&
                binop_member_operand_ok(a) && binop_member_operand_ok(b) &&
                a->left_child->kind == ND_LVAR && b->left_child->kind == ND_LVAR &&
                a->left_child->offset == b->left_child->offset;
        default:
            return false;
    }
}

// 条件の cmp と直後の return の間には、フラグを保存する jcc だけがある。
// 後始末が必要な return も、先に setcc で戻り値を確定してから処理する。
static const char* reusable_return_comparison(Node* cond, Node* ret) {
    if (cond->kind != ND_BINOP || !comparison_cc(cond->op.binop, false) ||
        !ret || ret->kind != ND_RETURN || ret->next || ret->scope_drops || ret->drop_frees) {
        return NULL;
    }
    Node* value = ret->left_child;
    if (!value || value->kind != ND_BINOP) {
        return NULL;
    }
    const char* cc = comparison_cc(value->op.binop, true);
    if (cc && same_comparison_operand(cond->left_child, value->left_child) &&
        same_comparison_operand(cond->right_child, value->right_child)) {
        return cc;
    }
    return NULL;
}

// 正の 2^k による切り下げ除算は算術右シフト、剰余は下位 k ビット。
// 被除数は評価済みで rax にある。
static bool emit_pow2_divmod(BinOp op, long divisor) {
    if (divisor <= 0 || (divisor & (divisor - 1))) {
        return false;
    }
    if (op == OP_DIV) {
        if (divisor != 1) {
            printf("sar rax, %d\n", __builtin_ctzl((unsigned long)divisor));
        }
    } else if (divisor == 1) {
        printf("xor eax, eax\n");
    } else if (fits_imm32(divisor - 1)) {
        printf("and rax, %ld\n", divisor - 1);
    } else if (divisor == 4294967296L) {
        printf("mov eax, eax\n");
    } else {
        // and r64 の即値は符号拡張されるため、シフトで上位ビットを落とす。
        int clear = 64 - __builtin_ctzl((unsigned long)divisor);
        printf("shl rax, %d\n", clear);
        printf("shr rax, %d\n", clear);
    }
    return true;
}

static int loop_invariant_offset(Node* node) {
    for (CgLoop* loop = cg_loops; loop; loop = loop->next) {
        if (loop->invariant_mod == node) {
            return loop->invariant_offset;
        }
    }
    return 0;
}

static void gen_binop(Node* node, bool flags_only) {
    int invariant = loop_invariant_offset(node);
    if (invariant) {
        printf("mov rax, [rbp-%d]\n", invariant);
        return;
    }
    if (node->op.binop == OP_AND) {
        int label = new_label();
        gen_rax(node->left_child);
        printf("cmp rax, 0\n");
        printf("je .Lfalse%d\n", label);
        gen_rax(node->right_child);
        printf("cmp rax, 0\n");
        printf("je .Lfalse%d\n", label);
        printf("mov rax, 1\n");
        printf("jmp .Lend%d\n", label);
        printf(".Lfalse%d:\n", label);
        printf("mov rax, 0\n");
        printf(".Lend%d:\n", label);
        return;
    } else if (node->op.binop == OP_OR) {
        int label = new_label();
        gen_rax(node->left_child);
        printf("cmp rax, 0\n");
        printf("jne .Ltrue%d\n", label);
        gen_rax(node->right_child);
        printf("cmp rax, 0\n");
        printf("jne .Ltrue%d\n", label);
        printf("mov rax, 0\n");
        printf("jmp .Lend%d\n", label);
        printf(".Ltrue%d:\n", label);
        printf("mov rax, 1\n");
        printf(".Lend%d:\n", label);
        return;
    }
    if (node->op.binop == OP_SHL || node->op.binop == OP_SHR) {
        // シフト（step 169）: 量は rcx の下位バイト cl で渡すため、
        // 即値・ローカル・メンバーの被演算子短絡は使わない。
        // 意味論は Python の固定幅版: 量が負なら実行時エラー
        // （定数は型検査がコンパイルエラーにする）、64以上なら
        // 左シフトは 0、右シフトは符号拡張の結果（0 か -1）。
        // x86 の量マスク（64 で割った余り）には任せない
        bool left = node->op.binop == OP_SHL;
        gen_rax(node->left_child);
        Node* right = node->right_child;
        if (right->kind == ND_NUM) {
            if (right->val >= 64) {
                if (left) {
                    printf("xor eax, eax\n");
                } else {
                    printf("sar rax, 63\n");
                }
            } else if (right->val > 0) {
                printf("%s rax, %ld\n", left ? "sal" : "sar", right->val);
            }
            return;
        }
        emit_push("rax");
        gen_rax(right);
        printf("mov rcx, rax\n");
        emit_pop("rax");
        cg_used_shift_error = 1;
        printf("cmp rcx, 0\n");
        if (spell_debug_mode) {
            printf("jl __spell_dbgerr%d\n", new_dbg_site_shift(node));
        } else {
            printf("jl __rt_spell_shift_error\n");
        }
        int label_big = new_label();
        int label_done = new_label();
        printf("cmp rcx, 64\n");
        printf("jae .Lshiftbig%d\n", label_big);
        printf("%s rax, cl\n", left ? "sal" : "sar");
        printf("jmp .Lshiftdone%d\n", label_done);
        printf(".Lshiftbig%d:\n", label_big);
        if (left) {
            printf("xor eax, eax\n");
        } else {
            printf("sar rax, 63\n");
        }
        printf(".Lshiftdone%d:\n", label_done);
        return;
    }
    Node* right = node->right_child;
    bool divmod = node->op.binop == OP_DIV || node->op.binop == OP_MOD;
    gen_rax(node->left_child);
    if (divmod && right->kind == ND_NUM && emit_pow2_divmod(node->op.binop, right->val)) {
        return;
    }
    if (node->op.binop == OP_MOD) {
        for (BoundedMod* plan = bounded_mods; plan; plan = plan->next) {
            if (plan->expr == node) {
                printf("lea rdx, [rax-%ld]\n", right->val);
                printf("test rdx, rdx\n");
                printf("cmovns rax, rdx\n");
                return;
            }
        }
    }
    if (!divmod && right->kind == ND_NUM && fits_imm32(right->val)) {
        // 右辺がリテラルなら即値オペランドにする（評価するものはない）
        char operand[32];
        snprintf(operand, sizeof(operand), "%ld", right->val);
        emit_binop_operand(node->op.binop, operand, flags_only);
        return;
    }
    int right_invariant = right->kind == ND_BINOP ? loop_invariant_offset(right) : 0;
    if (!divmod && right_invariant) {
        char operand[32];
        snprintf(operand, sizeof(operand), "[rbp-%d]", right_invariant);
        emit_binop_operand(node->op.binop, operand, flags_only);
        return;
    }
    if (!divmod && right->kind == ND_LVAR && !lvar_is_rw_param(right)) {
        // 右辺が単純なローカル読みならメモリオペランドにする。
        // 読み取りは左辺の評価の後なので、左辺が同じ変数を書き換えても
        // 従来どおり新しい値が見える。レジスタ割り当て済みなら
        // レジスタそのものがオペランドになる（step 111）
        char operand[32];
        const char* r = reg_name_for_offset(right->offset);
        if (r) {
            snprintf(operand, sizeof(operand), "%s", r);
        } else {
            snprintf(operand, sizeof(operand), "[rbp-%d]", right->offset);
        }
        emit_binop_operand(node->op.binop, operand, flags_only);
        return;
    }
    if (!divmod && right->kind == ND_MEMBER && binop_member_operand_ok(right)) {
        // 右辺が単純なメンバー読みなら、ベースを rcx に取って
        // フィールドをメモリ被演算子で直接演算する（step 131）。
        // ベースの読み取りは左辺の評価の後なので、左辺がベースを
        // 書き換えても従来どおり新しい値が見える
        Node* base = right->left_child;
        if (base->kind == ND_LVAR) {
            emit_mov_reg_from_var("rcx", base->offset);
        } else {
            emit_mov_reg_from_gvar("rcx", base->len, base->name);
        }
        char operand[40];
        snprintf(operand, sizeof(operand), "[rcx + %d]", right->offset);
        emit_binop_operand(node->op.binop, operand, flags_only);
        return;
    }
    if (divmod && right->kind == ND_NUM && fits_imm32(right->val)) {
        printf("mov rdi, %ld\n", right->val);
    } else if (divmod && right->kind == ND_LVAR && !lvar_is_rw_param(right)) {
        emit_mov_reg_from_var("rdi", right->offset);
    } else {
        // 一般形: 左辺を退避してから右辺を評価し、rcx へ移す
        emit_push("rax");
        gen_rax(right);
        printf("mov rcx, rax\n");
        emit_pop("rax");
        if (!divmod) {
            emit_binop_operand(node->op.binop, "rcx", flags_only);
            return;
        }
        printf("mov rdi, rcx\n");
    }
    // 配列長を使う円環添字（Deque 等）。成長規則や元の長さに
    // 依存せず、評価済みの長さが正の 2 冪だった場合だけマスクする。
    // 正の 2 冪での床剰余は負の被除数でも下位ビットに等しい。
    bool array_len_mod = node->op.binop == OP_MOD && right->kind == ND_LEN
        && right->left_child->type && right->left_child->type->kind == TY_ARRAY;
    int mod_label = 0;
    if (array_len_mod) {
        mod_label = new_label();
        printf("test rdi, rdi\n");
        printf("jle .Lmodlen_div%d\n", mod_label);
        printf("lea rcx, [rdi - 1]\n");
        printf("test rdi, rcx\n");
        printf("jne .Lmodlen_div%d\n", mod_label);
        printf("and rax, rcx\n");
        printf("jmp .Lmodlen_done%d\n", mod_label);
        printf(".Lmodlen_div%d:\n", mod_label);
    }
    // ここへ来るのは除算・剰余だけ。除数は rdi にあり、rax が被除数
    printf("cqo\n");
    printf("idiv rdi\n");
    emit_divmod_adjust(node->op.binop == OP_MOD);
    if (node->op.binop == OP_MOD) {
        printf("mov rax, rdx\n");
    }
    if (array_len_mod) {
        printf(".Lmodlen_done%d:\n", mod_label);
    }
}

// 条件が指定された真偽に一致したときだけ飛ぶ。比較の被演算子は
// 値を生成する場合と同じ経路で評価する。
static void gen_cond_jump(Node* node, bool when_true, const char* target, int label) {
    if (node->kind == ND_BINOP) {
        BinOp op = node->op.binop;
        const char* cc = comparison_cc(op, when_true);
        if (cc) {
            gen_binop(node, true);
            printf("j%s .L%s%d\n", cc, target, label);
            return;
        }
        if (op == OP_AND || op == OP_OR) {
            bool short_circuit_true = op == OP_OR;
            if (when_true == short_circuit_true) {
                gen_cond_jump(node->left_child, when_true, target, label);
                gen_cond_jump(node->right_child, when_true, target, label);
            } else {
                int skip = new_label();
                gen_cond_jump(node->left_child, short_circuit_true, "condskip", skip);
                gen_cond_jump(node->right_child, when_true, target, label);
                printf(".Lcondskip%d:\n", skip);
            }
            return;
        }
    }
    gen_rax(node);
    printf("cmp rax, 0\n");
    printf("j%s .L%s%d\n", when_true ? "ne" : "e", target, label);
}

// int → inf の変換（step 112）: ±INF へのクランプ。rcx を壊す
static void gen_rax_widen(Node* node) {
    gen_rax(node->left_child);
    printf("mov rcx, %ld\n", SPELL_INF_VALUE);
    printf("cmp rax, rcx\n");
    printf("cmovg rax, rcx\n");
    printf("neg rcx\n");
    printf("cmp rax, rcx\n");
    printf("cmovl rax, rcx\n");
}

// 有限値同士の add / sub の結果を ±INF へ潰すクランプ。
// |a|, |b| <= INF - 1 のため |結果| <= 2^63 - 2 で、int64 の
// オーバーフローは起きない。rax = 結果、r8 を壊す
static void emit_sat_clamp(int label) {
    printf("mov r8, %ld\n", SPELL_INF_VALUE);
    printf("cmp rax, r8\n");
    printf("jg .Lsatpos%d\n", label);
    printf("neg r8\n");
    printf("cmp rax, r8\n");
    printf("jge .Lsatdone%d\n", label);
    printf("mov rax, r8\n");
    printf("jmp .Lsatdone%d\n", label);
    printf(".Lsatpos%d:\n", label);
    printf("mov rax, %ld\n", SPELL_INF_VALUE);
    printf(".Lsatdone%d:\n", label);
}

// |x| == INF の判定列（x はレジスタ名）。4x == 0 かつ x != 0 と等価
// （x = ±INF のときだけ 4x が 2^64 で割り切れて 0 になり、x = 0 は
// 除外する。x = INT64_MIN でも 4x == 0 になるが、inf 型の値として
// は現れない）。真なら .L<oklabel> へ飛ばず、偽なら飛ぶ形ではなく、
// 「|x| == INF なら1つ目の分岐先、そうでなければ2つ目」へ飛ぶ
// 二分岐を出す用途に、呼び出し側で test を組み立てるための部品:
// rdx に 4x を作る
static void emit_4x(const char* reg) {
    printf("mov rdx, %s\n", reg);
    printf("add rdx, rdx\n");
    printf("add rdx, rdx\n");
}

// inf のエラー形への跳躍。debug モード（step 142）では地点スタブ
// 経由にして位置を運ぶ
static void emit_inf_error_jump(Node* node) {
    if (spell_debug_mode) {
        printf("jmp __spell_dbgerr%d\n", new_dbg_site(node, 1));
    } else {
        printf("jmp __rt_spell_inf_error\n");
    }
}

// inf 型の飽和二項演算（step 112）。被演算子の評価順と副作用の
// 順序は通常の二項演算と同じ（左→右）。エラー形は
// __rt_spell_inf_error へ飛んで異常終了する
static void gen_rax_satop(Node* node) {
    int label = new_label();
    BinOp op = node->op.binop;
    if (op == OP_DIV || op == OP_MOD) {
        gen_rax(node->left_child);
        emit_push("rax");
        gen_rax(node->right_child);
        printf("mov rdi, rax\n");
        emit_pop("rax");
        // |b| == INF の場合: inf / inf はエラー、有限 / inf は
        // div が 0・mod が被除数そのもの
        emit_4x("rdi");
        printf("test rdx, rdx\n");
        printf("jne .Lsatb%d\n", label);
        printf("test rdi, rdi\n");
        printf("je .Lsatb%d\n", label);
        // |b| == INF が確定。|a| == INF ならエラー
        emit_4x("rax");
        printf("test rdx, rdx\n");
        printf("jne .Lsatbaf%d\n", label);
        printf("test rax, rax\n");
        printf("je .Lsatbaf%d\n", label);
        emit_inf_error_jump(node);
        printf(".Lsatbaf%d:\n", label);
        if (op == OP_DIV) {
            printf("mov rax, 0\n");
        }
        printf("jmp .Lsatend%d\n", label);
        printf(".Lsatb%d:\n", label);
        if (op == OP_DIV) {
            // |a| == INF かつ b が有限（非ゼロ）なら符号で ±INF。
            // b == 0 は int と同じく無検査の経路（idiv の例外）へ
            emit_4x("rax");
            printf("test rdx, rdx\n");
            printf("jne .Lsatplain%d\n", label);
            printf("test rax, rax\n");
            printf("je .Lsatplain%d\n", label);
            printf("test rdi, rdi\n");
            printf("je .Lsatplain%d\n", label);
            printf("mov rcx, rax\n");
            printf("xor rcx, rdi\n");
            printf("test rcx, rcx\n");
            printf("js .Lsatneg%d\n", label);
            printf("mov rax, %ld\n", SPELL_INF_VALUE);
            printf("jmp .Lsatend%d\n", label);
            printf(".Lsatneg%d:\n", label);
            printf("mov rax, %ld\n", -SPELL_INF_VALUE);
            printf("jmp .Lsatend%d\n", label);
        }
        printf(".Lsatplain%d:\n", label);
        printf("cqo\n");
        printf("idiv rdi\n");
        emit_divmod_adjust(op == OP_MOD);
        if (op == OP_MOD) {
            printf("mov rax, rdx\n");
        }
        printf(".Lsatend%d:\n", label);
        return;
    }
    gen_rax(node->left_child);
    emit_push("rax");
    gen_rax(node->right_child);
    printf("mov rcx, rax\n");
    emit_pop("rax");
    if (op == OP_MUL) {
        // エラー形: inf * 0（どちら側でも）。0 が絡む場合は積を
        // 計算する前に振り分ける
        printf("test rcx, rcx\n");
        printf("je .Lsatb0%d\n", label);
        printf("test rax, rax\n");
        printf("je .Lsata0%d\n", label);
        printf("jmp .Lsatdo%d\n", label);
        printf(".Lsatb0%d:\n", label);
        emit_4x("rax");
        printf("test rdx, rdx\n");
        printf("jne .Lsatzero%d\n", label);
        printf("test rax, rax\n");
        printf("je .Lsatzero%d\n", label);
        emit_inf_error_jump(node);
        printf(".Lsata0%d:\n", label);
        emit_4x("rcx");
        printf("test rdx, rdx\n");
        printf("jne .Lsatzero%d\n", label);
        emit_inf_error_jump(node);
        printf(".Lsatzero%d:\n", label);
        printf("mov rax, 0\n");
        printf("jmp .Lsatend%d\n", label);
        printf(".Lsatdo%d:\n", label);
        // 符号判定（オーバーフロー時）に a と b が要るため退避する
        emit_push("rax");
        emit_push("rcx");
        printf("imul rax, rcx\n");
        printf("jo .Lsatovf%d\n", label);
        printf("mov r8, %ld\n", SPELL_INF_VALUE);
        printf("cmp rax, r8\n");
        printf("jg .Lsatpos%d\n", label);
        printf("neg r8\n");
        printf("cmp rax, r8\n");
        printf("jge .Lsatdone%d\n", label);
        printf("mov rax, r8\n");
        printf("jmp .Lsatdone%d\n", label);
        printf(".Lsatpos%d:\n", label);
        printf("mov rax, %ld\n", SPELL_INF_VALUE);
        printf("jmp .Lsatdone%d\n", label);
        printf(".Lsatovf%d:\n", label);
        // 積の符号は a と b の符号の xor で決まる（退避した値を使う）
        printf("mov rdx, [rsp+8]\n");
        printf("xor rdx, [rsp]\n");
        printf("test rdx, rdx\n");
        printf("js .Lsatneg%d\n", label);
        printf("mov rax, %ld\n", SPELL_INF_VALUE);
        printf("jmp .Lsatdone%d\n", label);
        printf(".Lsatneg%d:\n", label);
        printf("mov rax, %ld\n", -SPELL_INF_VALUE);
        printf(".Lsatdone%d:\n", label);
        emit_add_rsp(16);
        printf(".Lsatend%d:\n", label);
        return;
    }
    // OP_ADD / OP_SUB: 被演算子が ±INF の場合は先に振り分ける
    // （INF - 5 のように、結果を潰すだけでは番兵からずれてしまう
    // ため）。有限同士は通常演算＋クランプで足りる
    // a == +INF の場合
    printf("mov r8, %ld\n", SPELL_INF_VALUE);
    printf("cmp rax, r8\n");
    printf("je .Lsatainf%d\n", label);
    // a == -INF の場合
    printf("neg r8\n");
    printf("cmp rax, r8\n");
    printf("je .Lsataninf%d\n", label);
    // b == +INF の場合（a は有限）
    printf("mov r8, %ld\n", SPELL_INF_VALUE);
    printf("cmp rcx, r8\n");
    printf("je .Lsatbinf%d\n", label);
    // b == -INF の場合（a は有限）
    printf("neg r8\n");
    printf("cmp rcx, r8\n");
    printf("je .Lsatbninf%d\n", label);
    // 両方有限
    if (op == OP_ADD) {
        printf("add rax, rcx\n");
    } else {
        printf("sub rax, rcx\n");
    }
    emit_sat_clamp(label);
    printf("jmp .Lsatend%d\n", label);
    // a == +INF: ADD は b == -INF、SUB は b == +INF がエラー形。
    // それ以外は +INF のまま
    printf(".Lsatainf%d:\n", label);
    printf("mov r8, %ld\n", op == OP_ADD ? -SPELL_INF_VALUE : SPELL_INF_VALUE);
    printf("cmp rcx, r8\n");
    printf("je .Lsaterr%d\n", label);
    printf("mov rax, %ld\n", SPELL_INF_VALUE);
    printf("jmp .Lsatend%d\n", label);
    // a == -INF: ADD は b == +INF、SUB は b == -INF がエラー形。
    // それ以外は -INF のまま
    printf(".Lsataninf%d:\n", label);
    printf("mov r8, %ld\n", op == OP_ADD ? SPELL_INF_VALUE : -SPELL_INF_VALUE);
    printf("cmp rcx, r8\n");
    printf("je .Lsaterr%d\n", label);
    printf("mov rax, %ld\n", -SPELL_INF_VALUE);
    printf("jmp .Lsatend%d\n", label);
    // b == +INF（a は有限）: ADD は +INF、SUB は -INF
    printf(".Lsatbinf%d:\n", label);
    printf("mov rax, %ld\n", op == OP_ADD ? SPELL_INF_VALUE : -SPELL_INF_VALUE);
    printf("jmp .Lsatend%d\n", label);
    // b == -INF（a は有限）: ADD は -INF、SUB は +INF
    printf(".Lsatbninf%d:\n", label);
    printf("mov rax, %ld\n", op == OP_ADD ? -SPELL_INF_VALUE : SPELL_INF_VALUE);
    printf("jmp .Lsatend%d\n", label);
    printf(".Lsaterr%d:\n", label);
    emit_inf_error_jump(node);
    printf(".Lsatend%d:\n", label);
}

// int 同士の冪乗（step 105）: 繰り返し二乗法のループをその場に
// 展開する。呼び出しも配列確保もない。指数が負なら 0（型検査で
// 負の定数は弾いてあるので、ここに来るのは実行時に決まる負数
// だけ）、指数 0 なら 1（0 ** 0 も 1）。溢れは imul の回り込み
// （他の int 演算と同じ）。rcx = 指数、rax = 底、rdx = 結果
static void gen_rax_pow(Node* node) {
    int label = new_label();
    gen_rax(node->left_child);
    emit_push("rax");
    gen_rax(node->right_child);
    printf("mov rcx, rax\n");
    emit_pop("rax");
    printf("mov rdx, 1\n");
    printf("test rcx, rcx\n");
    printf("jns .Lpowtest%d\n", label);
    printf("mov rdx, 0\n");
    printf("jmp .Lpowdone%d\n", label);
    printf(".Lpowloop%d:\n", label);
    printf("test rcx, 1\n");
    printf("je .Lpowsq%d\n", label);
    printf("imul rdx, rax\n");
    printf(".Lpowsq%d:\n", label);
    printf("imul rax, rax\n");
    printf("shr rcx, 1\n");
    printf(".Lpowtest%d:\n", label);
    printf("test rcx, rcx\n");
    printf("jne .Lpowloop%d\n", label);
    printf(".Lpowdone%d:\n", label);
    printf("mov rax, rdx\n");
}

// 値を rax に入れて戻る（スタック増減なし）。
// 移行済みの種別だけをここで扱い、それ以外は gen + pop に落とす。
// gen は移行済みの種別に対してだけ gen_rax を呼ぶので、互いに
// 再帰し合うことはない（種別ごとに片方向）
static void gen_rax(Node* node) {
    switch (node->kind) {
        case ND_NUM: gen_rax_num(node); break;
        case ND_BOOL: gen_rax_num(node); break;
        case ND_LVAR:
        case ND_GVAR:
        case ND_CAPVAR: gen_rax_var(node); break;
        case ND_ASSIGN: gen_rax_assign(node); break;
        case ND_COPY: gen_rax_copy(node); break;
        case ND_TUPLE: gen_rax_tuple(node); break;
        case ND_TINDEX: gen_rax_tindex(node); break;
        case ND_TCOPY: gen_rax_tcopy(node); break;
        case ND_TBOX: gen_rax_tbox(node); break;
        case ND_MINMAX: gen_rax_minmax(node); break;
        case ND_POW: gen_rax_pow(node); break;
        case ND_INFLIT: gen_rax_num(node); break;
        case ND_SATOP: gen_rax_satop(node); break;
        case ND_WIDEN: gen_rax_widen(node); break;
        case ND_TOINT: gen_rax(node->left_child); break;
        case ND_RANGESUM:
            if (node->val == 3 && !cg_rangesum_active()) {
                gen_rax(node->left_child);
            } else {
                gen(node);
                emit_pop("rax");
            }
            break;
        case ND_RETURN: gen_rax_return(node, NULL); break;
        case ND_CONDITIONAL:
        case ND_IF: gen_rax_if(node, false); break;
        case ND_WHILE: gen_rax_while(node); break;
        case ND_BLOCK: gen_rax_block(node); break;
        case ND_BINOP: gen_binop(node, false); break;
        case ND_BREAK:
        case ND_CONTINUE:
            // break / continue は値を返さない: gen_push がスコープ
            // 解放と jmp だけを出し、push しない。default の
            // 「gen + pop」に落とすと、jmp の後ろに到達不能な pop が
            // 出るだけでなく、その pop の分だけ stack_depth が
            // ずれて、後続の呼び出しの静的パリティ（step 129）が
            // 壊れる。到達不能な pop は従来も実行されなかったため、
            // この変更で実行時の意味は変わらない
            gen(node);
            break;
        default:
            gen(node);
            emit_pop("rax");
            break;
    }
}

// 文として評価し、値を捨てる（スタック増減なし）。評価自体は省略しない
static void gen_discard(Node* node) {
    if (node->kind == ND_FUNCALL && node->debug_call && !spell_debug_mode) {
        // submit モードの debug()（step 142）: 引数の評価ごと何も
        // 出さない。debug_call の印は submit の型検査だけが付ける
        return;
    }
    if (node->kind == ND_IF) {
        gen_rax_if(node, true);
        return;
    }
    if (node->kind == ND_BLOCK) {
        cg_scope_push(node->scope_drops);
        for (Node* tail = node->body; tail; tail = tail->next) {
            gen_discard(tail);
        }
        // 複数代入の事後解放（step 101 残件）: 本体の後に生成する
        for (Node* f = node->drop_frees; f; f = f->next) {
            gen_discard(f);
        }
        // ブロック終了ドロップ（step 102）: 素抜けの経路
        if (node->scope_drops) {
            cg_scope_pop_emit();
        }
        return;
    }
    gen_rax(node);
}

// 値を 1 つ push して戻る（従来の契約）。
// 移行済みの種別は gen_rax + push として定義し、それ以外は gen_push に落とす
static void gen(Node* node) {
    switch (node->kind) {
        case ND_NUM:
        case ND_BOOL:
        case ND_LVAR:
        case ND_GVAR:
        case ND_CAPVAR:
        case ND_ASSIGN:
        case ND_COPY:
        case ND_TUPLE:
        case ND_TINDEX:
        case ND_TCOPY:
        case ND_TBOX:
        case ND_MINMAX:
        case ND_POW:
        case ND_INFLIT:
        case ND_SATOP:
        case ND_WIDEN:
        case ND_TOINT:
        case ND_IF:
        case ND_CONDITIONAL:
        case ND_WHILE:
        case ND_BLOCK:
        case ND_BINOP:
            gen_rax(node);
            emit_push("rax");
            break;
        case ND_RETURN:
            // return は値を push しない（従来どおり独自のエピローグで戻る）
            gen_rax(node);
            break;
        default:
            gen_push(node);
            break;
    }
}

// 未移行の種別だけを扱う従来の push 方式の生成。
// 移行済みの種別は gen が先に捌くので、ここへは来ない
static void gen_push(Node* node) {
    switch (node->kind) {
        case ND_UNARY: gen_unary(node); break;
        case ND_FUNCREF: gen_funcref(node); break;
        case ND_LAMBDA: gen_lambda(node); break;
        case ND_VCALL: gen_vcall(node); break;
        case ND_ARRAY: gen_array(node); break;
        case ND_APPEND: gen_append(node); break;
        case ND_INDEX: gen_index(node); break;
        case ND_LEN: gen_len(node); break;
        case ND_RANGESUM: gen_rangesum(node); break;
        case ND_UNPACK_LEN: gen_unpack_len(node); break;
        case ND_NEWARRAY: gen_newarray(node); break;
        case ND_FUNCALL: gen_funcall(node); break;
        case ND_MEMBER: gen_member(node); break;
        case ND_MCALL: gen_mcall(node); break;
        case ND_BREAK: {
            // 深さ（step 137）: 対象ループより内側のスコープを全て
            // 解放してから飛ぶ（emit_scopes_above が内側から順に
            // 解放する。深さ1なら従来と同じ）
            CgLoop* lp = cg_loop_at(node_exit_depth(node));
            if (!lp) {
                error_plain("ここでは`break`を使えません");
            }
            emit_scopes_above(lp->scope_depth);
            printf("jmp .Lend%d\n", lp->label);
            break;
        }
        case ND_CONTINUE: {
            CgLoop* lp = cg_loop_at(node_exit_depth(node));
            if (!lp) {
                error_plain("ここでは`continue`を使えません");
            }
            emit_scopes_above(lp->scope_depth);
            printf("jmp .Lcont%d\n", lp->label);
            break;
        }
        default:
            error_internal("コード生成で想定外の形式を検出しました");
            break;
    }
}

// ---- ランタイムヘルパ（step 59） ----
//
// 組み込みプリミティブの実体。到達可能なコードが使うプリミティブに
// 対応するものだけを出す（step 63）。配列のレイアウトは
// コンパイラが作るものと同一（要素の16バイト手前に容量、8バイト手前に
// 長さ。生成時は cap = len）で、[int] の
// [char] 配列と int だけを相手にする。libc のデータシンボルには
// 触らない（stderr へは fd 2 への write で出す）。一時バッファは
// 解放しない（生成コードは全体にそういう方針）
// ponytail: 一時バッファはリークする。ドライバ用途では問題にならない

// [char]（1バイト/要素の文字コード列、step 104）を NUL 終端の
// バイト列へ変換する。要素は既にバイトなので、そのまま写す。
// 入力 rdi = [char] 配列、出力 rax = バイト列、rdx = 長さ
static void emit_rt_chars_to_bytes() {
    printf("__rt_spell_chars_to_bytes:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("mov rbx, rdi\n");
    printf("mov r12, [rdi-%d]\n", layout_word_bytes());
    printf("lea rdi, [r12+1]\n");
    printf("call malloc\n");
    printf("xor rcx, rcx\n");
    printf(".Lrt_c2b_loop:\n");
    printf("cmp rcx, r12\n");
    printf("jae .Lrt_c2b_done\n");
    printf("mov dl, byte ptr [rbx+rcx]\n");
    printf("mov byte ptr [rax+rcx], dl\n");
    printf("inc rcx\n");
    printf("jmp .Lrt_c2b_loop\n");
    printf(".Lrt_c2b_done:\n");
    printf("mov byte ptr [rax+r12], 0\n");
    printf("mov rdx, r12\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
}

static void emit_rt_argc() {
    printf("__rt_spell_argc:\n");
    printf("mov rax, [rip + __spell_argc]\n");
    printf("ret\n");
}

// argv[i] を [char] 配列として返す。範囲外は空配列
static void emit_rt_argv_chars() {
    printf("__rt_spell_argv_chars:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("push r14\n");
    printf("mov rax, [rip + __spell_argv]\n");
    printf("test rax, rax\n");
    printf("je .Lrt_argv_empty\n");
    printf("cmp rdi, 0\n");
    printf("jl .Lrt_argv_empty\n");
    printf("cmp rdi, [rip + __spell_argc]\n");
    printf("jae .Lrt_argv_empty\n");
    printf("mov rbx, [rax+rdi*%d]\n", layout_word_bytes());
    printf("xor r12, r12\n");
    printf(".Lrt_argv_len:\n");
    printf("cmp byte ptr [rbx+r12], 0\n");
    printf("je .Lrt_argv_alloc\n");
    printf("inc r12\n");
    printf("jmp .Lrt_argv_len\n");
    printf(".Lrt_argv_alloc:\n");
    printf("mov rdi, r12\n");
    printf("add rdi, %d\n", layout_array_header_bytes());
    printf("call malloc\n");
    printf("mov r13, rax\n");
    emit_array_header_init("r13", "r12", "r12");
    printf("xor r14, r14\n");
    printf(".Lrt_argv_fill:\n");
    printf("cmp r14, r12\n");
    printf("jae .Lrt_argv_ret\n");
    printf("movzx rcx, byte ptr [rbx+r14]\n");
    printf("mov byte ptr [r13+r14+%d], cl\n", layout_array_header_bytes());
    printf("inc r14\n");
    printf("jmp .Lrt_argv_fill\n");
    printf(".Lrt_argv_ret:\n");
    printf("lea rax, [r13+%d]\n", layout_array_header_bytes());
    printf("jmp .Lrt_argv_epilogue\n");
    printf(".Lrt_argv_empty:\n");
    printf("mov rdi, %d\n", layout_array_header_bytes());
    printf("call malloc\n");
    emit_array_header_init_zero("rax");
    printf("add rax, %d\n", layout_array_header_bytes());
    printf(".Lrt_argv_epilogue:\n");
    printf("pop r14\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
}

// ファイル全体を [char] 配列として読む。成否は __spell_io_status へ
// （1 = 読めた、0 = 開けない・読み取りエラー）。失敗時は空配列を返す
static void emit_rt_read_file_chars() {
    printf("__rt_spell_read_file_chars:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("sub rsp, 24\n");
    printf("call __rt_spell_chars_to_bytes\n");
    printf("mov [rsp], rax\n");
    printf("mov word ptr [rsp+8], 0x6272\n");
    printf("mov byte ptr [rsp+10], 0\n");
    printf("mov rdi, [rsp]\n");
    printf("lea rsi, [rsp+8]\n");
    printf("call fopen\n");
    printf("test rax, rax\n");
    printf("je .Lrt_read_fail\n");
    printf("mov [rsp], rax\n");
    printf("xor rbx, rbx\n");
    printf("xor r12, r12\n");
    printf("xor r13, r13\n");
    printf(".Lrt_read_loop:\n");
    printf("mov rdi, [rsp]\n");
    printf("call fgetc\n");
    printf("cmp eax, -1\n");
    printf("je .Lrt_read_eof\n");
    printf("mov [rsp+8], eax\n");
    printf("cmp r12, r13\n");
    printf("jb .Lrt_read_store\n");
    printf("cmp r13, 0\n");
    printf("jne .Lrt_read_double\n");
    printf("mov r13, 256\n");
    printf("jmp .Lrt_read_grow\n");
    printf(".Lrt_read_double:\n");
    printf("add r13, r13\n");
    printf(".Lrt_read_grow:\n");
    printf("mov rdi, rbx\n");
    printf("mov rsi, r13\n");
    printf("call realloc\n");
    printf("test rax, rax\n");
    printf("je .Lrt_read_oom\n");
    printf("mov rbx, rax\n");
    printf(".Lrt_read_store:\n");
    printf("mov eax, [rsp+8]\n");
    printf("mov [rbx+r12], al\n");
    printf("inc r12\n");
    printf("jmp .Lrt_read_loop\n");
    printf(".Lrt_read_eof:\n");
    printf("mov rdi, [rsp]\n");
    printf("call ferror\n");
    printf("mov [rsp+16], rax\n");
    printf("mov rdi, [rsp]\n");
    printf("call fclose\n");
    printf("mov rax, [rsp+16]\n");
    printf("test rax, rax\n");
    printf("jne .Lrt_read_fail\n");
    printf("mov qword ptr [rip + __spell_io_status], 1\n");
    printf("mov rdi, r12\n");
    printf("add rdi, %d\n", layout_array_header_bytes());
    printf("call malloc\n");
    emit_array_header_init("rax", "r12", "r12");
    printf("xor rcx, rcx\n");
    printf(".Lrt_read_fill:\n");
    printf("cmp rcx, r12\n");
    printf("jae .Lrt_read_ret\n");
    printf("movzx rdx, byte ptr [rbx+rcx]\n");
    printf("mov byte ptr [rax+rcx+%d], dl\n", layout_array_header_bytes());
    printf("inc rcx\n");
    printf("jmp .Lrt_read_fill\n");
    printf(".Lrt_read_ret:\n");
    printf("add rax, %d\n", layout_array_header_bytes());
    printf("jmp .Lrt_read_epilogue\n");
    printf(".Lrt_read_oom:\n");
    printf("mov rdi, [rsp]\n");
    printf("call fclose\n");
    printf(".Lrt_read_fail:\n");
    printf("mov qword ptr [rip + __spell_io_status], 0\n");
    printf("mov rdi, %d\n", layout_array_header_bytes());
    printf("call malloc\n");
    emit_array_header_init_zero("rax");
    printf("add rax, %d\n", layout_array_header_bytes());
    printf(".Lrt_read_epilogue:\n");
    printf("add rsp, 24\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
}

// 標準入力（fd 0）の全内容を [char] 配列として読む（step 107 の
// 一括読み用）。read が 0（EOF）か負（エラー）を返したら、そこまで
// 読めた内容を返す。stderr への書き出し（fd 2 への write）と同じく、
// stdio の FILE* には触らない
static void emit_rt_read_stdin_chars() {
    printf("__rt_spell_read_stdin_chars:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("sub rsp, 8\n");
    printf("xor rbx, rbx\n");
    printf("xor r12, r12\n");
    printf("xor r13, r13\n");
    printf(".Lrt_stdin_loop:\n");
    printf("cmp r12, r13\n");
    printf("jb .Lrt_stdin_read\n");
    printf("cmp r13, 0\n");
    printf("jne .Lrt_stdin_double\n");
    printf("mov r13, 65536\n");
    printf("jmp .Lrt_stdin_grow\n");
    printf(".Lrt_stdin_double:\n");
    printf("add r13, r13\n");
    printf(".Lrt_stdin_grow:\n");
    printf("mov rdi, rbx\n");
    printf("mov rsi, r13\n");
    printf("call realloc\n");
    printf("test rax, rax\n");
    printf("je .Lrt_stdin_done\n");
    printf("mov rbx, rax\n");
    printf(".Lrt_stdin_read:\n");
    printf("xor rdi, rdi\n");
    printf("lea rsi, [rbx+r12]\n");
    printf("mov rdx, r13\n");
    printf("sub rdx, r12\n");
    printf("call read\n");
    printf("cmp rax, 0\n");
    printf("jle .Lrt_stdin_done\n");
    printf("add r12, rax\n");
    printf("jmp .Lrt_stdin_loop\n");
    printf(".Lrt_stdin_done:\n");
    printf("mov rdi, r12\n");
    printf("add rdi, %d\n", layout_array_header_bytes());
    printf("call malloc\n");
    emit_array_header_init("rax", "r12", "r12");
    printf("mov [rsp], rax\n");
    printf("test r12, r12\n");
    printf("je .Lrt_stdin_ret\n");
    printf("lea rdi, [rax+%d]\n", layout_array_header_bytes());
    printf("mov rsi, rbx\n");
    printf("mov rdx, r12\n");
    printf("call memcpy\n");
    printf(".Lrt_stdin_ret:\n");
    printf("mov rax, [rsp]\n");
    printf("add rax, %d\n", layout_array_header_bytes());
    printf("add rsp, 8\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
}

static void emit_rt_io_ok() {
    printf("__rt_spell_io_ok:\n");
    printf("mov rax, [rip + __spell_io_status]\n");
    printf("ret\n");
}

// 文字コード列をファイルへ書く。戻り値と __spell_io_status に成否
// （1 = 全部書けて閉じられた、0 = 失敗）
static void emit_rt_write_file_chars() {
    printf("__rt_spell_write_file_chars:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("push r14\n");
    printf("push r15\n");
    printf("sub rsp, 8\n");
    printf("mov r15, rsi\n");
    printf("call __rt_spell_chars_to_bytes\n");
    printf("mov r14, rax\n");
    printf("mov rdi, r15\n");
    printf("call __rt_spell_chars_to_bytes\n");
    printf("mov r12, rax\n");
    printf("mov r13, rdx\n");
    printf("mov word ptr [rsp], 0x6277\n");
    printf("mov byte ptr [rsp+2], 0\n");
    printf("mov rdi, r14\n");
    printf("lea rsi, [rsp]\n");
    printf("call fopen\n");
    printf("mov rbx, rax\n");
    printf("test rax, rax\n");
    printf("je .Lrt_write_fail\n");
    printf("mov rdi, r12\n");
    printf("mov rsi, 1\n");
    printf("mov rdx, r13\n");
    printf("mov rcx, rbx\n");
    printf("call fwrite\n");
    printf("cmp rax, r13\n");
    printf("jne .Lrt_write_bad\n");
    printf("mov rdi, rbx\n");
    printf("call fclose\n");
    printf("cmp eax, 0\n");
    printf("jne .Lrt_write_fail\n");
    printf("mov qword ptr [rip + __spell_io_status], 1\n");
    printf("mov rax, 1\n");
    printf("jmp .Lrt_write_epilogue\n");
    printf(".Lrt_write_bad:\n");
    printf("mov rdi, rbx\n");
    printf("call fclose\n");
    printf(".Lrt_write_fail:\n");
    printf("mov qword ptr [rip + __spell_io_status], 0\n");
    printf("xor rax, rax\n");
    printf(".Lrt_write_epilogue:\n");
    printf("add rsp, 8\n");
    printf("pop r15\n");
    printf("pop r14\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
}

// 文字コード列を fd 2（stderr）へ書く。write は部分的にしか書けない
// ことがあるので、全部書けるまで繰り返す。戻り値は書けたバイト数
static void emit_rt_stderr_chars() {
    printf("__rt_spell_stderr_chars:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("sub rsp, 8\n");
    printf("call __rt_spell_chars_to_bytes\n");
    printf("mov rbx, rax\n");
    printf("mov r12, rdx\n");
    printf("xor r13, r13\n");
    printf(".Lrt_stderr_loop:\n");
    printf("test r12, r12\n");
    printf("je .Lrt_stderr_done\n");
    printf("mov rdi, 2\n");
    printf("mov rsi, rbx\n");
    printf("mov rdx, r12\n");
    printf("call write\n");
    printf("cmp rax, 0\n");
    printf("jle .Lrt_stderr_done\n");
    printf("add rbx, rax\n");
    printf("add r13, rax\n");
    printf("sub r12, rax\n");
    printf("jmp .Lrt_stderr_loop\n");
    printf(".Lrt_stderr_done:\n");
    printf("mov rax, r13\n");
    printf("add rsp, 8\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
}

// 終了コードは rdi。libc の exit を名前で呼ぶと、利用者が同名の関数を
// 定義していた場合にそちらへ束縛されてしまうため、fflush(NULL) で
// stdio を流してから _exit で終わる（生成コードは atexit を登録しない
// ので、観測できる挙動は exit と同じ）
static void emit_rt_exit() {
    printf("__rt_spell_exit:\n");
    printf("push rdi\n");
    printf("xor edi, edi\n");
    printf("call fflush\n");
    printf("pop rdi\n");
    if (tuple_alloc_count_enabled()) {
        // _exit は atexit を通らないため、カウンタ有効時だけ直接報告する
        printf("push rdi\n");
        printf("call __spell_tuple_alloc_report\n");
        printf("pop rdi\n");
    }
    printf("sub rsp, 8\n");
    printf("call _exit\n");
}

// used は SpellBuiltin を添字とする使用ビット（到達可能性の走査で集める）。
// chars_to_bytes は3つのヘルパから呼ばれる部品で、それ自体は
// プリミティブではないため、呼び手の使用ビットから出すかどうかを決める
// キャッシュ付き区間和の実体（step 164）: rdi = 配列（要素0の
// 位置）、rsi = 下限、rdx = 上限、rcx = 終端を含むか。
// 範囲の正規化はスライスと同じ規約: 負数は末尾から数え、
// [0, 長さ] へ丸め、上限が下限以下なら空で 0（キャッシュは
// 作らない）。終端を含む形は上限を添え字として [-1, 長さ-1] へ
// 丸めてから +1 する。キャッシュ未構築（ヘッダ先頭ワードが 0）
// なら累積和を構築して格納し、以降は差分で O(1)。番兵 1
// （要素アドレスが逃げた配列）ではキャッシュせず直接足す
static void emit_rt_rangesum() {
    printf("__rt_spell_rangesum:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("push r14\n");
    printf("push r15\n");
    printf("sub rsp, 8\n");
    printf("mov rbx, rdi\n");
    printf("mov r12, rsi\n");
    printf("mov r13, rdx\n");
    printf("mov r14, [rbx-%d]\n", layout_word_bytes());
    // 下限の正規化
    printf("cmp r12, 0\n");
    printf("jge .Lrs_lo_pos\n");
    printf("add r12, r14\n");
    printf(".Lrs_lo_pos:\n");
    printf("cmp r12, 0\n");
    printf("jge .Lrs_lo_hi\n");
    printf("xor r12, r12\n");
    printf(".Lrs_lo_hi:\n");
    printf("cmp r12, r14\n");
    printf("jle .Lrs_lo_done\n");
    printf("mov r12, r14\n");
    printf(".Lrs_lo_done:\n");
    // 上限の正規化
    printf("test rcx, rcx\n");
    printf("je .Lrs_hi_excl\n");
    printf("cmp r13, 0\n");
    printf("jge .Lrs_hi_i_pos\n");
    printf("add r13, r14\n");
    printf(".Lrs_hi_i_pos:\n");
    printf("cmp r13, -1\n");
    printf("jge .Lrs_hi_i_hi\n");
    printf("mov r13, -1\n");
    printf(".Lrs_hi_i_hi:\n");
    printf("mov rax, r14\n");
    printf("dec rax\n");
    printf("cmp r13, rax\n");
    printf("jle .Lrs_hi_i_done\n");
    printf("mov r13, rax\n");
    printf(".Lrs_hi_i_done:\n");
    printf("inc r13\n");
    printf("jmp .Lrs_range\n");
    printf(".Lrs_hi_excl:\n");
    printf("cmp r13, 0\n");
    printf("jge .Lrs_hi_pos\n");
    printf("add r13, r14\n");
    printf(".Lrs_hi_pos:\n");
    printf("cmp r13, 0\n");
    printf("jge .Lrs_hi_hi\n");
    printf("xor r13, r13\n");
    printf(".Lrs_hi_hi:\n");
    printf("cmp r13, r14\n");
    printf("jle .Lrs_range\n");
    printf("mov r13, r14\n");
    printf(".Lrs_range:\n");
    printf("cmp r13, r12\n");
    printf("jle .Lrs_empty\n");
    printf("mov r15, [rbx-%d]\n", layout_array_header_bytes());
    printf("cmp r15, 1\n");
    printf("je .Lrs_direct\n");
    printf("test r15, r15\n");
    printf("jne .Lrs_have\n");
    // 累積和の構築
    printf("lea rdi, [r14+1]\n");
    printf("imul rdi, %d\n", layout_word_bytes());
    printf("call malloc\n");
    printf("mov r15, rax\n");
    printf("mov qword ptr [r15], 0\n");
    printf("xor rcx, rcx\n");
    printf(".Lrs_build:\n");
    printf("cmp rcx, r14\n");
    printf("jae .Lrs_built\n");
    printf("mov rax, [r15+rcx*%d]\n", layout_word_bytes());
    printf("add rax, [rbx+rcx*%d]\n", layout_word_bytes());
    printf("mov [r15+rcx*%d+%d], rax\n", layout_word_bytes(), layout_word_bytes());
    printf("inc rcx\n");
    printf("jmp .Lrs_build\n");
    printf(".Lrs_built:\n");
    printf("mov [rbx-%d], r15\n", layout_array_header_bytes());
    printf(".Lrs_have:\n");
    printf("mov rax, [r15+r13*%d]\n", layout_word_bytes());
    printf("sub rax, [r15+r12*%d]\n", layout_word_bytes());
    printf("jmp .Lrs_ret\n");
    printf(".Lrs_direct:\n");
    printf("xor rax, rax\n");
    printf("mov rcx, r12\n");
    printf(".Lrs_dloop:\n");
    printf("cmp rcx, r13\n");
    printf("jae .Lrs_ret\n");
    printf("add rax, [rbx+rcx*%d]\n", layout_word_bytes());
    printf("inc rcx\n");
    printf("jmp .Lrs_dloop\n");
    printf(".Lrs_empty:\n");
    printf("xor rax, rax\n");
    printf(".Lrs_ret:\n");
    printf("add rsp, 8\n");
    printf("pop r15\n");
    printf("pop r14\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
}

// 区間和キャッシュの番兵化（step 164）: rdi = 対象の値、
// rsi = 構造記述子（cg_rs_build_rec が作るバイト列）。記述子を
// 辿って、含まれる [int] 全てのヘッダへ番兵 1 を打つ（既存の
// キャッシュは解放）。戻り値は記述子の終端の次（呼び出し側は
// 捨てる）。rdi = 0 は記述子の読み飛ばしだけを行う
static void emit_rt_rangesum_disable() {
    printf("__rt_spell_rs_disable:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("push r14\n");
    printf("mov rbx, rdi\n");
    printf("mov r12, rsi\n");
    printf("movzx eax, byte ptr [r12]\n");
    printf("cmp al, %d\n", 'I');
    printf("je .Lrsd_i\n");
    printf("cmp al, %d\n", 'A');
    printf("je .Lrsd_a\n");
    printf("cmp al, %d\n", 'T');
    printf("je .Lrsd_t\n");
    printf("cmp al, %d\n", 'D');
    printf("je .Lrsd_d\n");
    printf("lea rax, [r12+1]\n");
    printf("jmp .Lrsd_ret\n");
    printf(".Lrsd_i:\n");
    printf("lea rax, [r12+1]\n");
    printf("test rbx, rbx\n");
    printf("je .Lrsd_ret\n");
    printf("cmp qword ptr [rbx-%d], 1\n", layout_array_header_bytes());
    printf("jbe .Lrsd_ret\n");
    printf("mov rdi, [rbx-%d]\n", layout_array_header_bytes());
    printf("mov qword ptr [rbx-%d], 1\n", layout_array_header_bytes());
    printf("mov r13, rax\n");
    printf("call free\n");
    printf("mov rax, r13\n");
    printf("jmp .Lrsd_ret\n");
    printf(".Lrsd_a:\n");
    printf("test rbx, rbx\n");
    printf("jne .Lrsd_a_live\n");
    printf("xor edi, edi\n");
    printf("lea rsi, [r12+1]\n");
    printf("call __rt_spell_rs_disable\n");
    printf("jmp .Lrsd_ret\n");
    printf(".Lrsd_a_live:\n");
    printf("mov r13, [rbx-%d]\n", layout_word_bytes());
    printf("xor r14, r14\n");
    printf(".Lrsd_a_loop:\n");
    printf("cmp r14, r13\n");
    printf("jae .Lrsd_a_done\n");
    printf("mov rdi, [rbx+r14*%d]\n", layout_word_bytes());
    printf("lea rsi, [r12+1]\n");
    printf("call __rt_spell_rs_disable\n");
    printf("inc r14\n");
    printf("jmp .Lrsd_a_loop\n");
    printf(".Lrsd_a_done:\n");
    printf("xor edi, edi\n");
    printf("lea rsi, [r12+1]\n");
    printf("call __rt_spell_rs_disable\n");
    printf("jmp .Lrsd_ret\n");
    printf(".Lrsd_t:\n");
    printf("movzx r13, byte ptr [r12+1]\n");
    printf("lea r12, [r12+2]\n");
    printf("xor r14, r14\n");
    printf(".Lrsd_t_loop:\n");
    printf("cmp r14, r13\n");
    printf("jae .Lrsd_t_done\n");
    printf("movzx eax, byte ptr [r12]\n");
    printf("inc r12\n");
    printf("test rbx, rbx\n");
    printf("jne .Lrsd_t_live\n");
    printf("xor edi, edi\n");
    printf("jmp .Lrsd_t_call\n");
    printf(".Lrsd_t_live:\n");
    printf("mov rdi, [rbx+rax*%d]\n", layout_word_bytes());
    printf(".Lrsd_t_call:\n");
    printf("mov rsi, r12\n");
    printf("call __rt_spell_rs_disable\n");
    printf("mov r12, rax\n");
    printf("inc r14\n");
    printf("jmp .Lrsd_t_loop\n");
    printf(".Lrsd_t_done:\n");
    printf("mov rax, r12\n");
    printf("jmp .Lrsd_ret\n");
    printf(".Lrsd_d:\n");
    printf("test rbx, rbx\n");
    printf("jne .Lrsd_d_live\n");
    printf("xor edi, edi\n");
    printf("jmp .Lrsd_d_call\n");
    printf(".Lrsd_d_live:\n");
    printf("mov rdi, [rbx]\n");
    printf(".Lrsd_d_call:\n");
    printf("lea rsi, [r12+1]\n");
    printf("call __rt_spell_rs_disable\n");
    printf(".Lrsd_ret:\n");
    printf("pop r14\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
}

// 配列ブロックの構造複製（step 82）: rdi = 要素0の位置、
// rsi = 内側の配列をあと何段複製するか、rdx = 最も内側の要素が
// char かどうかの葉フラグ（step 104）。新しいブロック
// （cap = len）を malloc して要素を写し、深さが残っていれば
// 要素の配列も再帰的に複製する。[fill; n] でリテラルな fill を
// 各スロットへ独立に入れるために使う。深さ 0 で葉が char の
// ときは要素が1バイトずつなので、確保サイズとコピーがバイト単位
// になる（[char] の複製）
static void emit_rt_copy_array() {
    printf("__rt_spell_copy_array:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("push r14\n");
    printf("push r15\n");
    printf("sub rsp, 8\n");
    printf("mov rbx, rdi\n");
    printf("mov r15, rsi\n");
    // 葉フラグは詰め物スロットに退避する（再帰呼び出しでも渡す）
    printf("mov [rsp], rdx\n");
    printf("mov r12, [rdi-%d]\n", layout_word_bytes());
    printf("cmp r15, 0\n");
    printf("jne .Lrt_copy_alloc8\n");
    printf("cmp qword ptr [rsp], 0\n");
    printf("je .Lrt_copy_alloc8\n");
    printf("lea rdi, [r12+%d]\n", layout_array_header_bytes());
    printf("jmp .Lrt_copy_allocd\n");
    printf(".Lrt_copy_alloc8:\n");
    printf("lea rdi, [r12+%d]\n", layout_array_header_bytes() / layout_word_bytes());
    printf("imul rdi, %d\n", layout_word_bytes());
    printf(".Lrt_copy_allocd:\n");
    printf("call malloc\n");
    printf("mov r13, rax\n");
    // step 164: コピーはキャッシュを引き継がない（ヘッダ初期化で 0）
    emit_array_header_init("r13", "r12", "r12");
    printf("cmp r15, 0\n");
    printf("jne .Lrt_copy_elems\n");
    printf("cmp qword ptr [rsp], 0\n");
    printf("je .Lrt_copy_elems\n");
    printf("xor rcx, rcx\n");
    printf(".Lrt_copy_bytes:\n");
    printf("cmp rcx, r12\n");
    printf("jae .Lrt_copy_recurse\n");
    printf("movzx rdx, byte ptr [rbx+rcx]\n");
    printf("mov byte ptr [r13+rcx+%d], dl\n", layout_array_header_bytes());
    printf("inc rcx\n");
    printf("jmp .Lrt_copy_bytes\n");
    printf(".Lrt_copy_elems:\n");
    printf("xor rcx, rcx\n");
    printf(".Lrt_copy_elems_loop:\n");
    printf("cmp rcx, r12\n");
    printf("jae .Lrt_copy_recurse\n");
    printf("mov rdx, [rbx+rcx*%d]\n", layout_word_bytes());
    printf("mov [r13+rcx*%d+%d], rdx\n", layout_word_bytes(), layout_array_header_bytes());
    printf("inc rcx\n");
    printf("jmp .Lrt_copy_elems_loop\n");
    printf(".Lrt_copy_recurse:\n");
    printf("cmp r15, 0\n");
    printf("je .Lrt_copy_done\n");
    printf("xor r14, r14\n");
    printf(".Lrt_copy_loop:\n");
    printf("cmp r14, r12\n");
    printf("jae .Lrt_copy_done\n");
    printf("mov rdi, [r13+r14*%d+%d]\n", layout_word_bytes(), layout_array_header_bytes());
    printf("mov rsi, r15\n");
    printf("sub rsi, 1\n");
    printf("mov rdx, [rsp]\n");
    printf("call __rt_spell_copy_array\n");
    printf("mov [r13+r14*%d+%d], rax\n", layout_word_bytes(), layout_array_header_bytes());
    printf("inc r14\n");
    printf("jmp .Lrt_copy_loop\n");
    printf(".Lrt_copy_done:\n");
    printf("lea rax, [r13+%d]\n", layout_array_header_bytes());
    printf("add rsp, 8\n");
    printf("pop r15\n");
    printf("pop r14\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
}

// 配列ブロックの決定的解放（step 101）: rdi = 要素0の位置
// （0 なら何もしない）、rsi = 内側の配列をあと何段解放するか。
// __rt_spell_copy_array の鏡像で、要素の配列を再帰的に解放してから
// ブロック自身（要素0の16バイト手前）を free する
static void emit_rt_free_array() {
    printf("__rt_spell_free_array:\n");
    printf("test rdi, rdi\n");
    printf("jne .Lrt_free_go\n");
    printf("ret\n");
    printf(".Lrt_free_go:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("push r14\n");
    printf("push r15\n");
    printf("sub rsp, 8\n");
    printf("mov rbx, rdi\n");
    printf("mov r15, rsi\n");
    printf("mov r12, [rdi-%d]\n", layout_word_bytes());
    printf("cmp r15, 0\n");
    printf("je .Lrt_free_block\n");
    printf("xor r14, r14\n");
    printf(".Lrt_free_loop:\n");
    printf("cmp r14, r12\n");
    printf("jae .Lrt_free_block\n");
    printf("mov rdi, [rbx+r14*%d]\n", layout_word_bytes());
    printf("mov rsi, r15\n");
    printf("sub rsi, 1\n");
    printf("call __rt_spell_free_array\n");
    printf("inc r14\n");
    printf("jmp .Lrt_free_loop\n");
    printf(".Lrt_free_block:\n");
    if (cg_rangesum_active()) {
        // step 164: 配列と一緒に区間和キャッシュも解放する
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
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
}

// クラスごとのインスタンス解放ヘルパ（step 125）: 配列フィールドは
// __rt_spell_free_array で深く解放する（要素がクラス型の配列は、
// free_array の深さ規約によりブロックだけが解放され、要素の
// インスタンスには触れない）。クラス型フィールドは深く解放しない
static void emit_rt_free_inst(Class* klass) {
    // 手書きランタイムはヘルパ群を使わず自前で整列を管理するが、
    // 本体の中の2つの呼び出し（配列フィールドの解放と free）だけは
    // emit_call 系を通る（step 129）。その地点の rsp は、入口から
    // push rbp / push rbx / sub rsp, 8 と積んだ分で16バイト境界に
    // そろっている。stack_depth は生成中の利用者関数の簿記なので、
    // この本体を出す間だけ実態に合わせて種を置き、後で戻す
    int saved_depth = stack_depth;
    stack_depth = 4;
    printf("__rt_spell_free_");
    print_klass_label(klass);
    printf(":\n");
    printf("test rdi, rdi\n");
    int go = new_label();
    printf("jne .L%d\n", go);
    printf("ret\n");
    printf(".L%d:\n", go);
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("sub rsp, 8\n");
    printf("mov rbx, rdi\n");
    for (Field* f = klass->fields; f; f = f->next) {
        if (f->type && f->type->kind == TY_ARRAY) {
            printf("mov rdi, [rbx + %d]\n", f->offset);
            emit_free_value_call(f->type, copy_depth(f->type));
        }
        if (f->type && f->type->kind == TY_TUPLE
                && !field_tuple_inline(f)) {
            // タプル型フィールド（step 157）はタプル用ヘルパで解放
            printf("mov rdi, [rbx + %d]\n", f->offset);
            emit_free_tuple_call(f->type);
        }
    }
    printf("mov rdi, rbx\n");
    emit_call(new_label(), NULL, 4, "free");
    printf("add rsp, 8\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
    stack_depth = saved_depth;
}

// タプル型ごとのコピー・解放ヘルパ本体（step 157）。登録された
// 型についてだけ出す。コピーは要素スロットごとの複製（配列要素は
// 構造複製、タプル要素は再帰複製、それ以外は値のまま）で、解放は
// その鏡像。フレームと stack_depth の種は emit_rt_free_inst と
// 同じ作法（コピー側は保存レジスタが1つ多いため種が1つ大きい）
static void emit_rt_copy_tuple(Type* t, int id) {
    int saved_depth = stack_depth;
    stack_depth = 5;
    printf("__rt_spell_copy_tuple_%d:\n", id);
    printf("test rdi, rdi\n");
    int go = new_label();
    printf("jne .L%d\n", go);
    printf("mov rax, rdi\n");
    printf("ret\n");
    printf(".L%d:\n", go);
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("sub rsp, 8\n");
    printf("mov rbx, rdi\n");
    if (tuple_alloc_count_enabled()) {
        printf("mov rcx, [rip + __spell_tuple_alloc_category]\n");
        printf("lea rdx, [rip + __spell_tuple_alloc_counts]\n");
        printf("inc qword ptr [rdx+rcx*%d]\n", layout_word_bytes());
    }
    printf("mov rdi, 1\n");
    printf("mov rsi, %d\n", layout_tuple_record_bytes(t));
    emit_call(new_label(), NULL, 6, "calloc");
    printf("mov r12, rax\n");
    emit_copy_tuple_components(t, 0, true);
    printf("mov rax, r12\n");
    printf("add rsp, 8\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
    stack_depth = saved_depth;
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
        }
    }
}

static void emit_rt_free_tuple(Type* t, int id) {
    int saved_depth = stack_depth;
    stack_depth = 4;
    printf("__rt_spell_free_tuple_%d:\n", id);
    printf("test rdi, rdi\n");
    int go = new_label();
    printf("jne .L%d\n", go);
    printf("ret\n");
    printf(".L%d:\n", go);
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("sub rsp, 8\n");
    printf("mov rbx, rdi\n");
    emit_free_tuple_components(t, 0);
    printf("mov rdi, rbx\n");
    emit_call(new_label(), NULL, 4, "free");
    printf("add rsp, 8\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
    stack_depth = saved_depth;
}

// 要素連鎖にタプルを含む配列型のコピー・解放ヘルパ本体（step 157
// 修正）。構造は __rt_spell_copy_array / free_array と同じ（要素数
// は [rdi-8]、ブロックは要素0の16バイト手前）で、要素の複製・解放
// だけを要素型で振り分ける: タプルはタプル用ヘルパ、タプルを含む
// 配列は再帰的にこのヘルパ、それ以外の配列は従来の深さ規約、
// スカラとクラス参照は値のまま（クラス実体はコンテナ内では回収
// しない既存規約どおり触れない）。フレームと stack_depth の種は
// タプル用ヘルパと同じ作法（保存レジスタの数に合わせる）
static void emit_rt_copy_atuple(Type* t, int id) {
    int es = layout_array_elem_stride(t);
    int saved_depth = stack_depth;
    stack_depth = 7;
    printf("__rt_spell_copy_atuple_%d:\n", id);
    printf("test rdi, rdi\n");
    int go = new_label();
    printf("jne .L%d\n", go);
    printf("mov rax, rdi\n");
    printf("ret\n");
    printf(".L%d:\n", go);
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("push r14\n");
    printf("sub rsp, 8\n");
    printf("mov rbx, rdi\n");
    printf("mov r12, [rdi-%d]\n", layout_word_bytes());
    if (es == layout_word_bytes()) {
        printf("lea rdi, [r12+%d]\n", layout_array_header_bytes() / layout_word_bytes());
        printf("imul rdi, %d\n", es);
    } else {
        printf("mov rdi, r12\n");
        printf("imul rdi, %d\n", es);
        printf("add rdi, %d\n", layout_array_header_bytes());
    }
    emit_call(new_label(), NULL, 6, "malloc");
    printf("mov r13, rax\n");
    emit_array_header_init("r13", "r12", "r12");
    printf("xor r14, r14\n");
    int loop = new_label();
    int done = new_label();
    printf(".L%d:\n", loop);
    printf("cmp r14, r12\n");
    printf("jae .L%d\n", done);
    Type* et = t->elem;
    if (cg_tuple_eligible(et)) {
        printf("mov rax, r14\n");
        printf("imul rax, %d\n", es);
        printf("lea rsi, [rbx+rax]\n");
        printf("lea rdi, [r13+rax+%d]\n", layout_array_header_bytes());
        emit_copy_tuple_words("rdi", "rsi", et->count, "rax");
    } else if (et->kind == TY_TUPLE) {
        printf("mov rdi, [rbx+r14*%d]\n", es);
        emit_copy_tuple_call(et, TUPLE_ALLOC_ARRAY_ELEM_COPY);
        printf("mov [r13+r14*%d+%d], rax\n", es, layout_array_header_bytes());
    } else if (et->kind == TY_ARRAY) {
        printf("mov rdi, [rbx+r14*%d]\n", es);
        emit_copy_array_typed_call(et);
        printf("mov [r13+r14*%d+%d], rax\n", es, layout_array_header_bytes());
    } else {
        printf("mov rdi, [rbx+r14*%d]\n", es);
        printf("mov rax, rdi\n");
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
    printf("pop rbp\n");
    printf("ret\n");
    stack_depth = saved_depth;
}

static void emit_rt_free_atuple(Type* t, int id) {
    int es = layout_array_elem_stride(t);
    int saved_depth = stack_depth;
    stack_depth = 6;
    printf("__rt_spell_free_atuple_%d:\n", id);
    printf("test rdi, rdi\n");
    int go = new_label();
    printf("jne .L%d\n", go);
    printf("ret\n");
    printf(".L%d:\n", go);
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("push rbx\n");
    printf("push r12\n");
    printf("push r13\n");
    printf("sub rsp, 8\n");
    printf("mov rbx, rdi\n");
    printf("mov r12, [rdi-%d]\n", layout_word_bytes());
    printf("xor r13, r13\n");
    int loop = new_label();
    int done = new_label();
    printf(".L%d:\n", loop);
    printf("cmp r13, r12\n");
    printf("jae .L%d\n", done);
    Type* et = t->elem;
    if ((et->kind == TY_TUPLE && !cg_tuple_eligible(et)) || et->kind == TY_ARRAY) {
        printf("mov rdi, [rbx+r13*%d]\n", es);
        emit_free_value_call(et, copy_depth(et));
    }
    printf("inc r13\n");
    printf("jmp .L%d\n", loop);
    printf(".L%d:\n", done);
    if (cg_rangesum_active()) {
        int nocache = new_label();
        printf("cmp qword ptr [rbx-%d], 1\n", layout_array_header_bytes());
        printf("jbe .L%d\n", nocache);
        printf("mov rdi, [rbx-%d]\n", layout_array_header_bytes());
        emit_call(new_label(), NULL, 4, "free");
        printf(".L%d:\n", nocache);
    }
    printf("lea rdi, [rbx-%d]\n", layout_array_header_bytes());
    emit_call(new_label(), NULL, 4, "free");
    printf("add rsp, 8\n");
    printf("pop r13\n");
    printf("pop r12\n");
    printf("pop rbx\n");
    printf("pop rbp\n");
    printf("ret\n");
    stack_depth = saved_depth;
}

// 登録されたタプル型全てのコピーヘルパ本体を出す。本体の生成中
// に入れ子型が新規登録されることがあるため、全て出し終えるまで
// 繰り返す。コピーヘルパは copy_array を使うことがあるため、
// その使用判定より前に出す。解放ヘルパは free_inst の本体から
// 登録される型もあるため、free_inst の後に出す（使う free_array
// の判定はさらに後にある）。要素連鎖にタプルを含む配列のヘルパ
// （atuple）も同じ進捗ループで出す（相互に登録し合うため）
static void emit_rt_tuple_copy_helpers(void) {
    bool progress = true;
    while (progress) {
        progress = false;
        for (TupleHelper* h = cg_tuple_helpers; h; h = h->next) {
            if (!h->copy_emitted) {
                h->copy_emitted = true;
                progress = true;
                emit_rt_copy_tuple(h->type, h->id);
            }
        }
        for (ArrayHelper* h = cg_array_helpers; h; h = h->next) {
            if (!h->copy_emitted) {
                h->copy_emitted = true;
                progress = true;
                emit_rt_copy_atuple(h->type, h->id);
            }
        }
    }
}

static void emit_rt_tuple_free_helpers(void) {
    bool progress = true;
    while (progress) {
        progress = false;
        for (TupleHelper* h = cg_tuple_helpers; h; h = h->next) {
            if (!h->free_emitted) {
                h->free_emitted = true;
                progress = true;
                emit_rt_free_tuple(h->type, h->id);
            }
        }
        for (ArrayHelper* h = cg_array_helpers; h; h = h->next) {
            if (!h->free_emitted) {
                h->free_emitted = true;
                progress = true;
                emit_rt_free_atuple(h->type, h->id);
            }
        }
    }
}

// タプル確保カウンタの終了時レポート（step 161）。カウンタ有効時
// だけ出す。stderr へ fd 2 の dprintf で分類ごとに1行出す
static void emit_tuple_alloc_report(void) {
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
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    for (int i = 0; i < TUPLE_ALLOC_CATEGORY_COUNT; i++) {
        printf("mov rdi, 2\n");
        printf("lea rsi, [rip + __spell_tuple_alloc_fmt_%d]\n", i);
        printf("mov rdx, [rip + __spell_tuple_alloc_counts + %d]\n",
            i * layout_word_bytes());
        printf("xor eax, eax\n");
        printf("call dprintf\n");
    }
    printf("pop rbp\n");
    printf("ret\n");
    for (int i = 0; i < TUPLE_ALLOC_CATEGORY_COUNT; i++) {
        char fmt[128];
        snprintf(fmt, sizeof(fmt), "spell tuple allocs: %s=%%ld\n", names[i]);
        printf("__spell_tuple_alloc_fmt_%d:\n", i);
        printf(".byte ");
        for (int j = 0; fmt[j]; j++) {
            if (j) {
                printf(", ");
            }
            printf("%d", (unsigned char)fmt[j]);
        }
        printf(", 0\n");
    }
}

// inf の未定義演算（inf - inf、inf * 0 など）が実行時に発生した
// ときの異常終了スタブ（step 112）。stderr へメッセージを出して
// 終了コード 1 で終わる。戻らないため、rsp は libc 呼び出しの
// 整列に合わせて切り捨てるだけでよい。メッセージバイト列は
// exit の直後に置く（実行がここへ落ちることはない）
static void emit_rt_inf_error() {
    static const char msg[] = "エラー: inf の未定義演算です（inf - inf、inf * 0 など）\n";
    printf("__rt_spell_inf_error:\n");
    printf("and rsp, -16\n");
    printf("mov rdi, 2\n");
    printf("lea rsi, [rip + __spell_inf_err_msg]\n");
    printf("mov rdx, %d\n", (int)(sizeof(msg) - 1));
    printf("call write\n");
    printf("mov rdi, 1\n");
    printf("call exit\n");
    printf("__spell_inf_err_msg:\n");
    printf(".byte ");
    for (int i = 0; msg[i]; i++) {
        if (i) {
            printf(", ");
        }
        printf("%d", (unsigned char)msg[i]);
    }
    printf("\n");
}

// 添え字が許可範囲（-len..len-1）の外だったときの異常終了スタブ
// （step 114）。inf のスタブと同じ形: stderr へメッセージを
// 出して終了コード 1 で終わる
static void emit_rt_index_error() {
    static const char msg[] = "エラー: 添え字が範囲外です\n";
    printf("__rt_spell_index_error:\n");
    printf("and rsp, -16\n");
    printf("mov rdi, 2\n");
    printf("lea rsi, [rip + __spell_index_err_msg]\n");
    printf("mov rdx, %d\n", (int)(sizeof(msg) - 1));
    printf("call write\n");
    printf("mov rdi, 1\n");
    printf("call exit\n");
    printf("__spell_index_err_msg:\n");
    printf(".byte ");
    for (int i = 0; msg[i]; i++) {
        if (i) {
            printf(", ");
        }
        printf("%d", (unsigned char)msg[i]);
    }
    printf("\n");
}

// 呼び出し整列のアサート（step 129）が検出したずれの異常終了
// スタブ。アサートモード（SPELL_ASSERT_CALL_ALIGN）でコンパイル
// した生成物でのみ出る。コンパイラの内部エラーを表すため、
// メッセージはその旨を明記する。他のエラースタブと同じ形
static void emit_rt_align_error() {
    static const char msg[] = "内部エラー: 呼び出し地点のスタック整列がずれています\n";
    printf("__rt_spell_align_error:\n");
    printf("and rsp, -16\n");
    printf("mov rdi, 2\n");
    printf("lea rsi, [rip + __spell_align_err_msg]\n");
    printf("mov rdx, %d\n", (int)(sizeof(msg) - 1));
    printf("call write\n");
    printf("mov rdi, 1\n");
    printf("call exit\n");
    printf("__spell_align_err_msg:\n");
    printf(".byte ");
    for (int i = 0; msg[i]; i++) {
        if (i) {
            printf(", ");
        }
        printf("%d", (unsigned char)msg[i]);
    }
    printf("\n");
}

// バイト列を `.byte` として出す（エラーメッセージの実体の形）
static void emit_byte_list(const char* bytes, int len) {
    if (len <= 0) {
        printf(".byte 0\n");
        return;
    }
    printf(".byte ");
    for (int i = 0; i < len; i++) {
        if (i) {
            printf(", ");
        }
        printf("%d", (unsigned char)bytes[i]);
    }
    printf("\n");
}

// debug モードのエラースタブ本体（step 142）。地点スタブが運んだ
// 位置（ebx = 行番号、r12 = ファイル名、r13 = その長さ）を、基本
// メッセージの後ろへ「（ファイル名: 行行目）」の形で続けて出す。
// 基本メッセージは改行なしで持ち、末尾の改行は位置の後ろに付く。
// rbx / r12 / r13 は被呼び出し側保存レジスタなので、libc の write
// を呼んでも位置情報は壊れない。rsp は切り捨て＋32バイトの作業
// 領域で16バイト整列を保つ（行番号の10進化はその領域へ後ろから
// 詰める）
static void emit_rt_error_debug_body(const char* msg_label, const char* msg, int msg_len) {
    printf("and rsp, -16\n");
    printf("sub rsp, 32\n");
    printf("mov rdi, 2\n");
    printf("lea rsi, [rip + %s]\n", msg_label);
    printf("mov rdx, %d\n", msg_len);
    printf("call write\n");
    printf("mov rdi, 2\n");
    printf("lea rsi, [rip + __spell_dbg_open]\n");
    printf("mov rdx, %d\n", (int)(sizeof(DBG_LOC_OPEN) - 1));
    printf("call write\n");
    printf("mov rdi, 2\n");
    printf("mov rsi, r12\n");
    printf("mov rdx, r13\n");
    printf("call write\n");
    printf("mov rdi, 2\n");
    printf("lea rsi, [rip + __spell_dbg_colon]\n");
    printf("mov rdx, %d\n", (int)(sizeof(DBG_LOC_COLON) - 1));
    printf("call write\n");
    int digit_label = new_label();
    printf("lea rcx, [rsp + 32]\n");
    printf("mov eax, ebx\n");
    printf("mov r8, 10\n");
    printf(".Ldbgdigit%d:\n", digit_label);
    printf("xor edx, edx\n");
    printf("div r8\n");
    printf("add rdx, 48\n");
    printf("dec rcx\n");
    printf("mov [rcx], dl\n");
    printf("test rax, rax\n");
    printf("jne .Ldbgdigit%d\n", digit_label);
    printf("mov rdi, 2\n");
    printf("mov rsi, rcx\n");
    printf("lea rdx, [rsp + 32]\n");
    printf("sub rdx, rcx\n");
    printf("call write\n");
    printf("mov rdi, 2\n");
    printf("lea rsi, [rip + __spell_dbg_tail]\n");
    printf("mov rdx, %d\n", (int)(sizeof(DBG_LOC_TAIL) - 1));
    printf("call write\n");
    printf("mov rdi, 1\n");
    printf("call exit\n");
    printf("%s:\n", msg_label);
    emit_byte_list(msg, msg_len);
}

// debug モードの添え字エラー・スタブ（step 142）。submit モードの
// emit_rt_index_error と同じ入口ラベルを持ち、位置つきで出す
static void emit_rt_index_error_debug() {
    static const char msg[] = "エラー: 添え字が範囲外です";
    printf("__rt_spell_index_error:\n");
    emit_rt_error_debug_body("__spell_index_err_msg", msg, (int)(sizeof(msg) - 1));
}

// 分解代入の個数が一致しない場合の異常終了スタブ（step 156）。
// 添え字のスタブと同じ形: stderr へメッセージを出して終了する
static void emit_rt_unpack_error() {
    static const char msg[] = "エラー: 分解代入の個数が一致しません\n";
    printf("__rt_spell_unpack_error:\n");
    printf("and rsp, -16\n");
    printf("mov rdi, 2\n");
    printf("lea rsi, [rip + __spell_unpack_err_msg]\n");
    printf("mov rdx, %d\n", (int)(sizeof(msg) - 1));
    printf("call write\n");
    printf("mov rdi, 1\n");
    printf("call exit\n");
    printf("__spell_unpack_err_msg:\n");
    printf(".byte ");
    for (int i = 0; msg[i]; i++) {
        if (i) {
            printf(", ");
        }
        printf("%d", (unsigned char)msg[i]);
    }
    printf("\n");
}

// debug モードの分解代入エラー・スタブ（step 142 の作法で位置つき）
static void emit_rt_unpack_error_debug() {
    static const char msg[] = "エラー: 分解代入の個数が一致しません";
    printf("__rt_spell_unpack_error:\n");
    emit_rt_error_debug_body("__spell_unpack_err_msg", msg, (int)(sizeof(msg) - 1));
}

// 負のシフト量の異常終了スタブ（step 169）。添え字のスタブと
// 同じ形: stderr へメッセージを出して終了コード 1 で終わる
static void emit_rt_shift_error() {
    static const char msg[] = "エラー: シフト量が負です\n";
    printf("__rt_spell_shift_error:\n");
    printf("and rsp, -16\n");
    printf("mov rdi, 2\n");
    printf("lea rsi, [rip + __spell_shift_err_msg]\n");
    printf("mov rdx, %d\n", (int)(sizeof(msg) - 1));
    printf("call write\n");
    printf("mov rdi, 1\n");
    printf("call exit\n");
    printf("__spell_shift_err_msg:\n");
    printf(".byte ");
    for (int i = 0; msg[i]; i++) {
        if (i) {
            printf(", ");
        }
        printf("%d", (unsigned char)msg[i]);
    }
    printf("\n");
}

// debug モードの負シフト量エラー・スタブ（step 142 の作法で位置つき）
static void emit_rt_shift_error_debug() {
    static const char msg[] = "エラー: シフト量が負です";
    printf("__rt_spell_shift_error:\n");
    emit_rt_error_debug_body("__spell_shift_err_msg", msg, (int)(sizeof(msg) - 1));
}

// debug モードの inf エラー・スタブ（step 142）
static void emit_rt_inf_error_debug() {
    static const char msg[] = "エラー: inf の未定義演算です（inf - inf、inf * 0 など）";
    printf("__rt_spell_inf_error:\n");
    emit_rt_error_debug_body("__spell_inf_err_msg", msg, (int)(sizeof(msg) - 1));
}

// 地点スタブと、位置表示の断片・ファイル名の実体を出す（step 142、
// debug モード専用）。地点スタブは位置レジスタを積んで共通スタブ
// へ飛ぶだけのもの
static void emit_dbg_sites() {
    const char* user_name = src_name ? src_name : "";
    for (DbgSite* s = cg_dbg_sites; s; s = s->next) {
        const char* file = s->from_prelude ? spell_prelude_src_name : user_name;
        printf("__spell_dbgerr%d:\n", s->label);
        printf("mov ebx, %d\n", s->line);
        printf("lea r12, [rip + %s]\n", s->from_prelude ? "__spell_file_prelude" : "__spell_file_user");
        printf("mov r13, %d\n", (int)strlen(file));
        printf("jmp %s\n", s->is_inf ? "__rt_spell_inf_error" : s->is_unpack ? "__rt_spell_unpack_error" : s->is_shift ? "__rt_spell_shift_error" : "__rt_spell_index_error");
    }
    printf("__spell_dbg_open:\n");
    emit_byte_list(DBG_LOC_OPEN, (int)(sizeof(DBG_LOC_OPEN) - 1));
    printf("__spell_dbg_colon:\n");
    emit_byte_list(DBG_LOC_COLON, (int)(sizeof(DBG_LOC_COLON) - 1));
    printf("__spell_dbg_tail:\n");
    emit_byte_list(DBG_LOC_TAIL, (int)(sizeof(DBG_LOC_TAIL) - 1));
    printf("__spell_file_user:\n");
    emit_byte_list(user_name, (int)strlen(user_name));
    printf("__spell_file_prelude:\n");
    emit_byte_list(spell_prelude_src_name, (int)strlen(spell_prelude_src_name));
}

// step 176: [rbp-32, rbp-12) に最大20文字を末尾から置く。
// 大きさは符号なしで扱い、INT64_MIN も一桁につき div 一回で変換する。
// 入力は rdi、結果の先頭は rsi。
static void emit_int_decimal_digits(void) {
    int digit = new_label();
    int done = new_label();
    printf("lea rsi, [rbp-12]\n");
    printf("mov rax, rdi\n");
    printf("neg rax\n");
    printf("test rdi, rdi\n");
    printf("cmovns rax, rdi\n");
    printf("mov ecx, 10\n");
    printf(".L%d:\n", digit);
    printf("xor edx, edx\n");
    printf("div rcx\n");
    printf("add dl, 48\n");
    printf("dec rsi\n");
    printf("mov [rsi], dl\n");
    printf("test rax, rax\n");
    printf("jne .L%d\n", digit);
    printf("test rdi, rdi\n");
    printf("jns .L%d\n", done);
    printf("dec rsi\n");
    printf("mov byte ptr [rsi], 45\n");
    printf(".L%d:\n", done);
}

static void emit_rt_int_to_str(void) {
    Class* str_class = find_class("str", 3);
    int header = layout_array_header_bytes();
    int saved_depth = stack_depth;
    stack_depth = 6; // 戻りアドレス、rbp、32バイトの作業領域
    printf("__rt_spell_int_to_str:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("sub rsp, 32\n");
    emit_int_decimal_digits();
    printf("mov [rbp-8], rsi\n");
    printf("lea rdi, [rbp-12+%d]\n", header);
    printf("sub rdi, rsi\n");
    emit_call(new_label(), NULL, 6, "malloc");
    printf("mov rsi, [rbp-8]\n");
    printf("lea rcx, [rbp-12]\n");
    printf("sub rcx, rsi\n");
    emit_array_header_init("rax", "rcx", "rcx");
    printf("lea rdi, [rax+%d]\n", header);
    printf("mov [rbp-8], rdi\n");
    printf("rep movsb\n");
    // 配列はフィールドへの書き戻し時に単独で解放され得る。
    printf("mov edi, %d\n", layout_class_instance_bytes(str_class));
    emit_call(new_label(), NULL, 6, "malloc");
    printf("mov rcx, [rbp-8]\n");
    printf("mov [rax+%d], rcx\n", str_class->fields->offset);
    printf("leave\n");
    printf("ret\n");
    stack_depth = saved_depth;
}

static void emit_rt_print_int(void) {
    int saved_depth = stack_depth;
    stack_depth = 6; // 戻りアドレス、rbp、32バイトの作業領域
    printf("__rt_spell_print_int:\n");
    printf("push rbp\n");
    printf("mov rbp, rsp\n");
    printf("sub rsp, 32\n");
    emit_int_decimal_digits();
    printf("mov byte ptr [rbp-12], 0\n");
    printf("mov rdi, rsi\n");
    emit_call(new_label(), NULL, 4, "puts");
    printf("xor eax, eax\n");
    printf("leave\n");
    printf("ret\n");
    stack_depth = saved_depth;
}

static void emit_rt_print_str(void) {
    int done = new_label();
    printf("__rt_spell_print_str:\n");
    printf("mov rdx, [rdi-%d]\n", layout_word_bytes());
    printf("test rdx, rdx\n");
    printf("jz .L%d\n", done);
    printf("mov esi, 1\n");
    printf("mov rcx, [rip + stdout@GOTPCREL]\n");
    printf("mov rcx, [rcx]\n");
    int saved_depth = stack_depth;
    stack_depth = 1; // 戻りアドレス
    emit_call(new_label(), NULL, 6, "fwrite");
    stack_depth = saved_depth;
    printf(".L%d:\nxor eax, eax\nret\n", done);
}

static void emit_rt_array_eq(SpellBuiltin builtin) {
    int different = new_label();
    int same = new_label();
    printf("%s:\n", builtin_rt_name(builtin));
    printf("mov rdx, [rdi-%d]\n", layout_word_bytes());
    printf("cmp rdx, [rsi-%d]\n", layout_word_bytes());
    printf("jne .L%d\n", different);
    printf("test rdx, rdx\n");
    printf("jz .L%d\n", same);
    if (builtin == BUILTIN_INT_ARRAY_EQ) {
        printf("lea rdx, [rdx*%d]\n", layout_word_bytes());
    }
    // ヘルパ入口では戻りアドレスの1ワードが積まれている。
    int saved_depth = stack_depth;
    stack_depth = 1;
    emit_call(new_label(), NULL, 6, "memcmp");
    stack_depth = saved_depth;
    printf("test eax, eax\n");
    printf("jne .L%d\n", different);
    printf(".L%d:\nmov eax, 1\nret\n", same);
    printf(".L%d:\nxor eax, eax\nret\n", different);
}

static void emit_rt_int_array_count(void) {
    int loop = new_label();
    int done = new_label();
    int word = layout_word_bytes();
    printf("%s:\n", builtin_rt_name(BUILTIN_INT_ARRAY_COUNT));
    printf("xor eax, eax\n");
    printf("mov rcx, [rdi-%d]\n", word);
    printf("test rcx, rcx\n");
    printf("jz .L%d\n", done);
    printf("lea rcx, [rdi+rcx*%d]\n", word);
    printf("xor edx, edx\n");
    printf(".L%d:\n", loop);
    printf("cmp [rdi], rsi\n");
    printf("sete dl\n");
    printf("add rax, rdx\n");
    printf("add rdi, %d\n", word);
    printf("cmp rdi, rcx\n");
    printf("jne .L%d\n", loop);
    printf(".L%d:\nret\n", done);
}

static void emit_rt_int_array_sum(void) {
    int loop = new_label();
    int tail = new_label();
    int done = new_label();
    int word = layout_word_bytes();
    printf("%s:\n", builtin_rt_name(BUILTIN_INT_ARRAY_SUM));
    printf("xor eax, eax\n");
    printf("mov rcx, [rdi-%d]\n", word);
    printf("mov rdx, rcx\n");
    printf("shr rdx, 1\n");
    printf("jz .L%d\n", tail);
    // SSE2 の各レーンも通常の int 加算と同じく下位 64 ビットを残す。
    printf("pxor xmm0, xmm0\n");
    printf(".L%d:\n", loop);
    printf("movdqu xmm1, [rdi]\n");
    printf("paddq xmm0, xmm1\n");
    printf("add rdi, %d\n", 2 * word);
    printf("dec rdx\n");
    printf("jnz .L%d\n", loop);
    printf("movdqa xmm1, xmm0\n");
    printf("psrldq xmm1, %d\n", word);
    printf("paddq xmm0, xmm1\n");
    printf("movq rax, xmm0\n");
    printf(".L%d:\n", tail);
    printf("test cl, 1\n");
    printf("jz .L%d\n", done);
    printf("add rax, [rdi]\n");
    printf(".L%d:\nret\n", done);
}

static void emit_rt_int_array_max(void) {
    int loop = new_label();
    int done = new_label();
    int word = layout_word_bytes();
    printf("%s:\n", builtin_rt_name(BUILTIN_INT_ARRAY_MAX));
    printf("mov rax, rsi\n");
    printf("mov rcx, [rdi-%d]\n", word);
    printf("lea rcx, [rdi+rcx*%d]\n", word);
    printf("add rdi, %d\n", word);
    printf("cmp rdi, rcx\n");
    printf("je .L%d\n", done);
    printf(".L%d:\n", loop);
    printf("mov rdx, [rdi]\n");
    printf("cmp rax, rdx\n");
    printf("cmovl rax, rdx\n");
    printf("add rdi, %d\n", word);
    printf("cmp rdi, rcx\n");
    printf("jne .L%d\n", loop);
    printf(".L%d:\nret\n", done);
}

static void emit_rt_str_lt(void) {
    int result = new_label();
    int word = layout_word_bytes();
    printf("__rt_spell_str_lt:\n");
    printf("mov rax, [rdi-%d]\n", word);
    printf("mov rcx, [rsi-%d]\n", word);
    printf("mov rdx, rax\n");
    printf("cmp rax, rcx\n");
    printf("cmova rdx, rcx\n");
    // 共通部分が空または同値なら、長さの差の符号を使う。
    printf("sub rax, rcx\n");
    printf("test rdx, rdx\n");
    printf("jz .L%d\n", result);

    // 戻りアドレスと長さの差の2ワードで libc 呼び出しを整列する。
    int saved_depth = stack_depth;
    stack_depth = 1;
    emit_push("rax");
    emit_call(new_label(), NULL, 6, "memcmp");
    emit_pop("rdx");
    stack_depth = saved_depth;

    printf("movsxd rax, eax\n");
    printf("test eax, eax\n");
    printf("cmovz rax, rdx\n");
    printf(".L%d:\n", result);
    printf("shr rax, 63\n");
    printf("ret\n");
}

static void emit_rt_str_find(void) {
    int empty = new_label();
    int missing = new_label();
    int single = new_label();
    int result = new_label();
    int word = layout_word_bytes();
    printf("__rt_spell_str_find:\n");
    printf("mov rcx, [rsi-%d]\n", word);
    printf("test rcx, rcx\n");
    printf("jz .L%d\n", empty);
    printf("mov rax, [rdi-%d]\n", word);
    printf("cmp rax, rcx\n");
    printf("jb .L%d\n", missing);

    // libc 呼び出し後に添字へ戻せるよう、検索元を退避する。
    // 戻りアドレスと退避したポインタの2ワードで呼び出しは整列する。
    int saved_depth = stack_depth;
    stack_depth = 1;
    emit_push("rdi");
    printf("cmp rcx, 1\n");
    printf("je .L%d\n", single);
    printf("mov rdx, rsi\n");
    printf("mov rsi, rax\n");
    emit_call(new_label(), NULL, 6, "memmem");
    printf("jmp .L%d\n", result);
    printf(".L%d:\n", single);
    printf("movzx esi, byte ptr [rsi]\n");
    printf("mov rdx, rax\n");
    emit_call(new_label(), NULL, 6, "memchr");
    printf(".L%d:\n", result);
    emit_pop("rdx");
    stack_depth = saved_depth;

    printf("test rax, rax\n");
    printf("jz .L%d\n", missing);
    printf("sub rax, rdx\n");
    printf("ret\n");
    printf(".L%d:\nxor eax, eax\nret\n", empty);
    printf(".L%d:\nmov rax, -1\nret\n", missing);
}

// step 218: 新しい str が所有する配列に ASCII 大文字化の結果を直接書く。
static void emit_rt_str_upper(void) {
    Class* str_class = find_class("str", 3);
    int word = layout_word_bytes();
    int header = layout_array_header_bytes();
    int vector_loop = new_label();
    int tail = new_label();
    int scalar_loop = new_label();
    int done = new_label();
    int saved_depth = stack_depth;
    stack_depth = 1; // 戻りアドレス
    printf("__rt_spell_str_upper:\n");
    emit_push("rdi");
    printf("mov rdi, [rdi-%d]\n", word);
    printf("add rdi, %d\n", header);
    emit_call(new_label(), NULL, 6, "malloc");
    emit_pop("rsi");
    printf("mov rdx, [rsi-%d]\n", word);
    emit_array_header_init("rax", "rdx", "rdx");
    printf("lea rdi, [rax+%d]\n", header);
    emit_push("rdi");

    // SSE2: 31 を足すと a-z は符号付きの -128 から -103 に写る。
    // -102 との比較でその範囲だけを選ぶ。
    printf("cmp rdx, 16\njb .L%d\n", tail);
    printf("mov eax, 0x1f1f1f1f\nmovd xmm2, eax\npshufd xmm2, xmm2, 0\n");
    printf("mov eax, 0x9a9a9a9a\nmovd xmm3, eax\npshufd xmm3, xmm3, 0\n");
    printf("mov eax, 0x20202020\nmovd xmm4, eax\npshufd xmm4, xmm4, 0\n");
    printf(".L%d:\n", vector_loop);
    printf("movdqu xmm0, [rsi]\n");
    printf("movdqa xmm1, xmm3\n");
    printf("movdqa xmm5, xmm0\npaddb xmm5, xmm2\n");
    printf("pcmpgtb xmm1, xmm5\npand xmm1, xmm4\npsubb xmm0, xmm1\n");
    printf("movdqu [rdi], xmm0\n");
    printf("add rsi, 16\nadd rdi, 16\nsub rdx, 16\n");
    printf("cmp rdx, 16\njae .L%d\n", vector_loop);

    printf(".L%d:\ntest rdx, rdx\njz .L%d\n", tail, done);
    printf(".L%d:\n", scalar_loop);
    printf("movzx eax, byte ptr [rsi]\n");
    printf("lea ecx, [rax-97]\nlea r8d, [rax-32]\n");
    printf("cmp ecx, 25\ncmovbe eax, r8d\n");
    printf("mov [rdi], al\ninc rsi\ninc rdi\ndec rdx\n");
    printf("jnz .L%d\n", scalar_loop);

    // 配列はフィールドへの書き戻し時に単独で解放され得る。
    printf(".L%d:\n", done);
    printf("mov edi, %d\n", layout_class_instance_bytes(str_class));
    emit_call(new_label(), NULL, 6, "malloc");
    emit_pop("rcx");
    printf("mov [rax+%d], rcx\n", str_class->fields->offset);
    printf("ret\n");
    stack_depth = saved_depth;
}

// rdi = self、rsi = lo、rdx = hi。境界は 0 <= lo <= hi <= self.len。
static void emit_rt_int_array_slice(void) {
    int header = layout_array_header_bytes();
    int stride = layout_word_bytes();
    int saved_depth = stack_depth;
    int done = new_label();
    stack_depth = 4; // 戻りアドレスと24バイトの作業領域
    printf("%s:\n", builtin_rt_name(BUILTIN_INT_ARRAY_SLICE));
    printf("sub rsp, 24\n");
    printf("sub rdx, rsi\n");
    printf("lea rsi, [rdi+rsi*%d]\n", stride);
    printf("mov [rsp], rsi\n");
    printf("mov [rsp+8], rdx\n");
    printf("lea rdi, [rdx*%d+%d]\n", stride, header);
    emit_call(new_label(), NULL, 6, "malloc");
    printf("mov rdx, [rsp+8]\n");
    emit_array_header_init("rax", "rdx", "rdx");
    printf("add rax, %d\n", header);
    printf("test rdx, rdx\n");
    printf("je .L%d\n", done);
    printf("mov rdi, rax\n");
    printf("mov rsi, [rsp]\n");
    printf("imul rdx, %d\n", stride);
    emit_call(new_label(), NULL, 6, "memcpy");
    printf(".L%d:\n", done);
    printf("add rsp, 24\n");
    printf("ret\n");
    stack_depth = saved_depth;
}

static void emit_runtime_helpers(int used) {
    if (used & (1 << BUILTIN_STR_UPPER)) {
        emit_rt_str_upper();
    }
    if (used & (1 << BUILTIN_INT_ARRAY_SLICE)) {
        emit_rt_int_array_slice();
    }
    if (used & (1 << BUILTIN_STR_LT)) {
        emit_rt_str_lt();
    }
    if (used & (1 << BUILTIN_PRINT_STR)) {
        emit_rt_print_str();
    }
    if (used & (1 << BUILTIN_STR_FIND)) {
        emit_rt_str_find();
    }
    if (used & (1 << BUILTIN_CHAR_ARRAY_EQ)) {
        emit_rt_array_eq(BUILTIN_CHAR_ARRAY_EQ);
    }
    if (used & (1 << BUILTIN_INT_ARRAY_EQ)) {
        emit_rt_array_eq(BUILTIN_INT_ARRAY_EQ);
    }
    if (used & (1 << BUILTIN_INT_ARRAY_COUNT)) {
        emit_rt_int_array_count();
    }
    if (used & (1 << BUILTIN_INT_ARRAY_MAX)) {
        emit_rt_int_array_max();
    }
    if (used & (1 << BUILTIN_INT_ARRAY_SUM)) {
        emit_rt_int_array_sum();
    }
    if (used & (1 << BUILTIN_PRINT_INT)) {
        emit_rt_print_int();
    }
    if (used & (1 << BUILTIN_INT_TO_STR)) {
        emit_rt_int_to_str();
    }
    if (used & ((1 << BUILTIN_READ_FILE_CHARS) | (1 << BUILTIN_WRITE_FILE_CHARS) | (1 << BUILTIN_STDERR_CHARS))) {
        emit_rt_chars_to_bytes();
    }
    if (used & (1 << BUILTIN_ARGC)) {
        emit_rt_argc();
    }
    if (used & (1 << BUILTIN_ARGV_CHARS)) {
        emit_rt_argv_chars();
    }
    if (used & (1 << BUILTIN_READ_FILE_CHARS)) {
        emit_rt_read_file_chars();
    }
    if (used & (1 << BUILTIN_READ_STDIN_CHARS)) {
        emit_rt_read_stdin_chars();
    }
    if (used & (1 << BUILTIN_IO_OK)) {
        emit_rt_io_ok();
    }
    if (used & (1 << BUILTIN_WRITE_FILE_CHARS)) {
        emit_rt_write_file_chars();
    }
    if (used & (1 << BUILTIN_STDERR_CHARS)) {
        emit_rt_stderr_chars();
    }
    if (used & (1 << BUILTIN_EXIT)) {
        emit_rt_exit();
    }
}

// 純粋な補間式の評価後に、各 int をスタック上で一度だけ桁取りする。
// リテラルと int.__str__ が 0 に返す共有 str は実行時の内容を読む。
// 合計長が決まったら、最終 str が所有する配列へ各部品をまとめて写す。
static void emit_rt_fstr(void) {
    int saved_depth = stack_depth;
    stack_depth = 1;
    printf("__rt_spell_fstr:\n");
    emit_push("rbx");
    emit_push("r12");
    emit_push("r13");
    emit_push("r14");
    printf("mov rbx, rdi\n");
    printf("mov r12, rdi\n");
    printf("imul rsi, %d\n", FSTR_PART_BYTES);
    printf("lea r13, [rdi+rsi]\n");
    printf("xor r14d, r14d\n");
    printf(".Lrt_fstr_measure:\n");
    printf("mov rax, [r12]\n");
    printf("cmp qword ptr [r12+8], 0\n");
    printf("je .Lrt_fstr_literal\n");
    printf("mov r8, rax\n");
    printf("test rax, rax\n");
    printf("jne .Lrt_fstr_integer\n");
    emit_str_literal_ref(cg_fstr_zero_lit);
    printf(".Lrt_fstr_literal:\n");
    printf("mov rdi, [rax]\n");
    printf("mov rcx, [rdi-8]\n");
    printf("jmp .Lrt_fstr_part\n");
    printf(".Lrt_fstr_integer:\n");
    printf("lea rdi, [r12+%d]\n", FSTR_PART_BYTES);
    printf("jns .Lrt_fstr_digits\n");
    // MIN_INT も符号なしの絶対値として扱える。
    printf("neg rax\n");
    printf(".Lrt_fstr_digits:\n");
    printf("mov esi, 10\n");
    printf(".Lrt_fstr_digit:\n");
    printf("xor edx, edx\n");
    printf("div rsi\n");
    printf("add dl, 48\n");
    printf("dec rdi\n");
    printf("mov [rdi], dl\n");
    printf("test rax, rax\n");
    printf("jne .Lrt_fstr_digit\n");
    printf("test r8, r8\n");
    printf("jns .Lrt_fstr_digit_len\n");
    printf("dec rdi\n");
    printf("mov byte ptr [rdi], 45\n");
    printf(".Lrt_fstr_digit_len:\n");
    printf("lea rcx, [r12+%d]\n", FSTR_PART_BYTES);
    printf("sub rcx, rdi\n");
    printf(".Lrt_fstr_part:\n");
    printf("mov [r12], rdi\n");
    printf("mov [r12+8], rcx\n");
    printf("add r14, rcx\n");
    printf("add r12, %d\n", FSTR_PART_BYTES);
    printf("cmp r12, r13\n");
    printf("jb .Lrt_fstr_measure\n");

    int header = layout_array_header_bytes();
    printf("lea rdi, [r14+%d]\n", header);
    emit_call(new_label(), NULL, 6, "malloc");
    emit_array_header_init("rax", "r14", "r14");
    printf("lea r12, [rax+%d]\n", header);
    printf("mov rdi, r12\n");
    printf(".Lrt_fstr_copy:\n");
    printf("mov rsi, [rbx]\n");
    printf("mov rcx, [rbx+8]\n");
    printf("rep movsb\n");
    printf("add rbx, %d\n", FSTR_PART_BYTES);
    printf("cmp rbx, r13\n");
    printf("jb .Lrt_fstr_copy\n");
    printf("mov edi, %d\n", layout_word_bytes());
    emit_call(new_label(), NULL, 6, "malloc");
    printf("mov [rax], r12\n");
    emit_pop("r14");
    emit_pop("r13");
    emit_pop("r12");
    emit_pop("rbx");
    printf("ret\n");
    stack_depth = saved_depth;
}

// ---- 到達可能性（step 63） ----
//
// 出力する関数を、入口（main と __spell_init）から実際に辿れるものだけに
// 絞る。prelude の全関数を常に出していると、簡単なプログラムでも
// アセンブリが数千行になり、提出コードが膨らんでしまうため。
// 辿り方は codegen が出す呼び出しと正確に対応させる:
//   ND_FUNCALL … 組み込みなら使用ビットを立てる。__init__ が解決されて
//     いれば（構築を含む）node->func への辺。素の呼び出しは codegen も
//     名前で出すので、関数一覧から名前で引く（getchar のような libc 側
//     の名前は一覧に無いので辺にならない）
//   ND_MCALL / ND_MEMBER（func 付き）… node->func への辺
//   ND_MINMAX … クラス経路の `__lt__`（node->func）への辺
//   ND_FUNCREF … 関数値として使われるので、指す関数への辺
//   ND_LAMBDA … node->func（ラムダ本体）への辺。値はどこからでも
//     呼ばれうるが、辺はラムダ式のある場所からだけ張る
// コード生成が評価する子ノードを辿る。
// 関数には辿る前に印を付けるので、再帰・相互再帰でも止まる

static int cg_used_builtins;
static int cg_used_copy_array;
static int cg_used_rangesum;
static int cg_used_rangesum_disable;

static Function* find_plain_function(char* name, int len) {
    for (Function* fn = cg_functions; fn; fn = fn->next) {
        if (!fn->klass && fn->len == len && !memcmp(fn->name, name, len)) {
            return fn;
        }
    }
    return NULL;
}

// step 183: prelude の方向配列だけ、参照から初期化文へ辺を張る。
static Node* cg_direction_init[2];
static bool cg_direction_used[2];

static int direction_global(const Node* node) {
    if (node->kind == ND_GVAR && node->len == 4 && !memcmp(node->name, "DIR", 3)) {
        if (node->name[3] == '4') return 0;
        if (node->name[3] == '8') return 1;
    }
    return -1;
}

// prelude を変更しても、定数だけで Pos2 を構築する形に限る。
static int removable_direction_init(Node* stmt) {
    if (stmt->kind != ND_ASSIGN || stmt->right_child->kind != ND_ARRAY) {
        return -1;
    }
    int dir = direction_global(stmt->left_child);
    if (dir < 0) {
        return -1;
    }
    for (Node* elem = stmt->right_child->body; elem; elem = elem->next) {
        if (elem->kind != ND_FUNCALL || !elem->klass
                || elem->klass->len != 4 || memcmp(elem->klass->name, "Pos2", 4)
                || !elem->func || !elem->func->from_prelude
                || elem->func->nparams != 3 || !init_is_trivial(elem->func, 2)) {
            return -1;
        }
        for (Node* arg = elem->args; arg; arg = arg->next) {
            if (arg->kind != ND_NUM
                    && !(arg->kind == ND_BINOP && arg->op.binop == OP_SUB
                        && arg->left_child->kind == ND_NUM && arg->right_child->kind == ND_NUM)) {
                return -1;
            }
        }
    }
    return dir;
}

// step 217: コンパイラが合成した prelude 入口で、既知の初期値を
// 代入する文だけを、グローバルからの到達辺に変える。
static struct {
    const char* name;
    NodeKind kind;
    long value;
    Node* init;
    bool used;
} cg_std_globals[] = {
    {"__char_strs", ND_ARRAY, 0, NULL, false},
    {"__char_strs_ready", ND_BINOP, 0, NULL, false},
    {"__frac_max", ND_NUM, LONG_MAX, NULL, false},
    {"__frac_min", ND_NUM, LONG_MIN, NULL, false},
    {"__stdin_buf", ND_ARRAY, 0, NULL, false},
    {"__stdin_pos", ND_NUM, 0, NULL, false},
    {"__stdin_len", ND_NUM, 0, NULL, false},
    {"__stdin_ready", ND_BINOP, 0, NULL, false},
};

static int std_global_index(const char* name, int len) {
    if (len < 2 || name[0] != '_' || name[1] != '_') {
        return -1;
    }
    for (size_t i = 0; i < sizeof(cg_std_globals) / sizeof(*cg_std_globals); i++) {
        if (name_is(name, len, cg_std_globals[i].name)) {
            return (int)i;
        }
    }
    return -1;
}

static int std_init_index(Node* stmt) {
    return stmt->kind == ND_ASSIGN && stmt->left_child->kind == ND_GVAR
        ? std_global_index(stmt->left_child->name, stmt->left_child->len) : -1;
}

static bool matches_std_init(Node* stmt, int i) {
    Node* rhs = stmt->right_child;
    if (stmt->scope_drops || stmt->drop_frees) {
        return false;
    }
    switch (cg_std_globals[i].kind) {
        case ND_ARRAY:
            return rhs->kind == ND_ARRAY && !rhs->body;
        case ND_BINOP:
            return rhs->kind == ND_BINOP && rhs->op.binop == OP_EQ
                && rhs->left_child->kind == ND_NUM && rhs->left_child->val == 1
                && rhs->right_child->kind == ND_NUM && rhs->right_child->val == 0;
        default: {
            long value;
            return const_int_value(rhs, &value) && value == cg_std_globals[i].value;
        }
    }
}

static bool unused_std_global(int i) {
    return i >= 0 && cg_std_globals[i].init && !cg_std_globals[i].used;
}

static void mark_function(Function* fn);
// str は参照型で、キャッシュの要素や静的リテラルにも別名が
// 付きうる。書き換え元の別名を証明しないので、利用者のコードに
// 書き換え経路やキャッシュの直接参照があれば融合を無効にする。
static bool observes_char_cache(Node* node) {
    for (Node* n = node; n; n = n->next) {
        if ((n->kind == ND_GVAR && (name_is(n->name, n->len, "__char_strs")
                    || name_is(n->name, n->len, "__char_strs_ready")))
                || (n->kind == ND_MEMBER && name_is(n->name, n->len, "_chars"))) {
            return true;
        }
        if ((n->kind == ND_MEMBER || n->kind == ND_MCALL) && n->func) {
            Function* fn = n->func;
            if (str_method(fn, "__setitem__") || str_method(fn, "__init__")
                    || (fn->from_prelude && fn->klass
                        && name_is(fn->klass->name, fn->klass->len, "StrIter")
                        && name_is(fn->name, fn->len, "__set_current__"))) {
                return true;
            }
        }
        Node* children[] = {n->left_child, n->right_child, n->cond, n->then,
            n->els, n->init, n->inc, n->body, n->args == n->right_child ? NULL : n->args,
            n->drop_frees, n->reresolve};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            if (observes_char_cache(children[i])) {
                return true;
            }
        }
    }
    return false;
}

static Field* char_compare_field(Function* prog, Node* prelude_body) {
    // debug の範囲外エラーは従来の prelude 内の位置を表示する。
    if (spell_debug_mode || !cg_str_class || !prelude_body) {
        return NULL;
    }
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn->from_prelude && fn->body != prelude_body
                && observes_char_cache(fn->body)) {
            return NULL;
        }
    }
    Field* field = cg_str_class->fields;
    if (field && !field->next && name_is(field->name, field->len, "_chars")
            && field->type->kind == TY_ARRAY && field->type->elem->kind == TY_CHAR) {
        return field;
    }
    return NULL;
}

static void walk_reachable_node(Node* n);

static void walk_reachable(Node* node) {
    for (Node* n = node; n; n = n->next) {
        if (n == cg_direction_init[0] || n == cg_direction_init[1]) {
            continue;
        }
        int i = std_init_index(n);
        if (i < 0 || n != cg_std_globals[i].init) {
            walk_reachable_node(n);
        }
    }
}

static void walk_reachable_node(Node* n) {
    if (n->kind == ND_FUNCALL && n->lit_id > 0) {
        // gen_funcall は静的参照だけを出し、構築処理を呼ばない。
        return;
    }
    int dir = direction_global(n);
    if (dir >= 0 && cg_direction_init[dir] && !cg_direction_used[dir]) {
        cg_direction_used[dir] = true;
        walk_reachable_node(cg_direction_init[dir]);
    }
    if (n->kind == ND_GVAR) {
        int i = std_global_index(n->name, n->len);
        if (unused_std_global(i)) {
            cg_std_globals[i].used = true;
            walk_reachable_node(cg_std_globals[i].init);
        }
    }
    if (n->kind == ND_MCALL && n->fstr_parts) {
        // gen_fstr が評価する整数式だけを辿る。合成された
        // __add__ と __str__ は呼ばれないが、式中のグローバルは読む。
        Node* chain = n;
        for (int i = n->fstr_parts - 1; i > 0; i--) {
            if (chain->args->lit_id <= 0) {
                walk_reachable_node(chain->args->left_child);
            }
            chain = chain->left_child;
        }
        if (chain->lit_id <= 0) {
            walk_reachable_node(chain->left_child);
        }
        if (!cg_fstr_zero_lit) {
            cg_fstr_zero_lit = register_str_lit("0", 1);
        }
        return;
    }
    if (n->kind == ND_NEWARRAY && n->left_child && n->left_child->type
            && n->left_child->type->kind == TY_ARRAY) {
        // 配列型の fill の [fill; n] は構造複製のヘルパが要る
        cg_used_copy_array = 1;
    }
    if (n->kind == ND_RANGESUM) {
        if (n->val >= 3) {
            cg_used_rangesum_disable = 1;
        } else {
            cg_used_rangesum = 1;
        }
    }
    if (n->kind == ND_COPY) {
        // 束縛コピー（step 96）も同じヘルパが要る
        cg_used_copy_array = 1;
    }
    if (n->kind == ND_ASSIGN && n->drop_old) {
        // 付け替え・要素の上書きドロップ（step 101）
        cg_used_free_array = 1;
    }
    if (n->kind == ND_SATOP) {
        // inf の飽和演算はエラー形の飛び先が要る（step 112）
        cg_used_inf_error = 1;
    }
    if (n->scope_drops) {
        // ブロック終了ドロップ・文の一時値ドロップ（step 102）
        cg_used_free_array = 1;
    }
    if (n->kind == ND_APPEND && n->append_free_old) {
        // append の成長時の古いブロック解放（step 101）
        cg_used_free_array = 1;
    }
    unsigned char byte;
    bool unequal;
    Node* get = char_compare_getitem(n, &byte, &unequal);
    if (get) {
        walk_reachable(get->left_child);
        walk_reachable(get->args);
        return;
    }
    bool skip_children = false;
    if (n->kind == ND_FUNCALL) {
        if (n->debug_call && !spell_debug_mode) {
            // submit モードの debug()（step 142）: 引数の評価ごと
            // 消えるため、引数側の到達可能性も数えない
            skip_children = true;
        } else if (n->builtin) {
            cg_used_builtins |= 1 << n->builtin;
        } else if (n->func) {
            mark_function(n->func);
        } else if (!n->klass) {
            mark_function(find_plain_function(n->name, n->len));
        }
    } else if (n->kind == ND_MCALL && !n->array_repeat_fill) {
        if (n->builtin == BUILTIN_INT_ARRAY_SLICE) {
            cg_used_builtins |= 1 << n->builtin;
        } else {
            mark_function(mcall_target(n));
        }
    } else if (n->kind == ND_MINMAX) {
        // クラス経路の `__lt__`（ネイティブ経路では NULL）
        mark_function(n->func);
    } else if (n->kind == ND_MEMBER) {
        if (n->func) {
            mark_function(n->func);
        }
    } else if (n->kind == ND_VCALL && n->vcall_target) {
        mark_function(n->vcall_target);
    } else if (n->kind == ND_FUNCREF) {
        if (n->func) {
            mark_function(n->func);
        } else {
            mark_function(find_plain_function(n->name, n->len));
        }
    } else if (n->kind == ND_LAMBDA) {
        // 配列型のキャプチャは環境へ詰めるときに構造複製が要る
        for (Capture* c = n->captures; c; c = c->next) {
            if (c->type && c->type->kind == TY_ARRAY) {
                cg_used_copy_array = 1;
            }
        }
        if (n->func) {
            mark_function(n->func);
        } else {
            // ジェネリクスのクローンでは func がリセットされることが
            // ある（typecheck の check_lambda と同じ引き直し）
            for (Function* f = cg_functions; f; f = f->next) {
                if (f->is_lambda && f->len == n->len && !memcmp(f->name, n->name, n->len)) {
                    mark_function(f);
                    break;
                }
            }
        }
    }
    if (!skip_children) {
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
        walk_reachable(n->reresolve);
    }
}

static void mark_function(Function* fn) {
    if (!fn || fn->reachable) {
        return;
    }
    fn->reachable = true;
    if (fn->drop_vars) {
        // 終了時ドロップ（step 101）が解放ヘルパを使う
        cg_used_free_array = 1;
    }
    walk_reachable(fn->body);
}

static Node* mark_reachable(Function* prog) {
    cg_functions = prog;
    cg_fstr_zero_lit = 0;
    cg_used_builtins = 0;
    cg_used_copy_array = 0;
    cg_used_rangesum = 0;
    cg_used_rangesum_disable = 0;
    cg_rs_descs = NULL;
    cg_rs_desc_count = 0;
    cg_used_free_array = 0;
    cg_used_inf_error = 0;
    cg_used_index_error = 0;
    cg_used_unpack_error = 0;
    cg_used_shift_error = 0;
    memset(cg_direction_init, 0, sizeof(cg_direction_init));
    memset(cg_direction_used, 0, sizeof(cg_direction_used));
    for (size_t i = 0; i < sizeof(cg_std_globals) / sizeof(*cg_std_globals); i++) {
        cg_std_globals[i].init = NULL;
        cg_std_globals[i].used = false;
    }
    Node* prelude_body = NULL;
    for (Function* fn = prog; fn; fn = fn->next) {
        if (!fn->name_tok && !fn->klass && fn->len == 20
                && !memcmp(fn->name, "__spell_prelude_init", 20)
                && fn->body->kind == ND_BLOCK) {
            prelude_body = fn->body;
            for (Node* stmt = prelude_body->body; stmt; stmt = stmt->next) {
                int dir = removable_direction_init(stmt);
                if (dir >= 0) {
                    cg_direction_init[dir] = stmt;
                }
                int i = std_init_index(stmt);
                if (i >= 0 && !cg_std_globals[i].init && matches_std_init(stmt, i)) {
                    cg_std_globals[i].init = stmt;
                }
            }
            break;
        }
    }
    cg_str_class = find_class("str", 3);
    cg_char_compare_field = char_compare_field(prog, prelude_body);
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn->klass) {
            continue;
        }
        if ((fn->len == 4 && !memcmp(fn->name, "main", 4))
                || (fn->len == 12 && !memcmp(fn->name, "__spell_init", 12))
                || (fn->len == 20 && !memcmp(fn->name, "__spell_prelude_init", 20))) {
            mark_function(fn);
        }
    }
    if (prelude_body) {
        // 必要な文はその場に残し、初期化順序を保つ。
        Node** link = &prelude_body->body;
        while (*link) {
            if ((*link == cg_direction_init[0] && !cg_direction_used[0])
                    || (*link == cg_direction_init[1] && !cg_direction_used[1])) {
                *link = (*link)->next;
            } else {
                link = &(*link)->next;
            }
        }
    }
    return prelude_body;
}

// ---- 生成アセンブリのピープホール最適化（step 122） ----
//
// 生成テキストへの後処理。emit 層はラベルを断片 printf で組み立てる
// 箇所が多く、1行保持の組み合わせが難しいため、最終テキストを
// 行単位で書き換える方式にした。対象は .text セクションの命令
// 行だけで、.data / .bss のディレクティブには触らない。隣接とは
// 間に行が一切無いことで、ラベル定義行・セクション切り替え行が
// 間に入れば組み合わせない。
//
// 規則（push/pop はフラグを変えず、組にすれば rsp も正味ゼロ）:
//   push R  / pop R   （同じレジスタ）→ 両方消す
//   push R1 / pop R2  （違うレジスタ）→ mov R2, R1
// オペランドはレジスタのみ（rsp は除外。メモリ operand は対象外）。

static bool is_gp64_without_rsp(const char* reg, int len) {
    static const char* regs[] = {
        "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp",
        "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15",
    };
    for (int i = 0; i < (int)(sizeof(regs) / sizeof(regs[0])); i++) {
        if (len == (int)strlen(regs[i]) && !memcmp(reg, regs[i], len)) {
            return true;
        }
    }
    return false;
}

// 行が `push <reg>` / `pop <reg>` だけなら true を返し、reg に
// レジスタ名、is_push に向きを返す
static bool parse_push_pop(const char* line, int len, bool* is_push, char* reg) {
    int i = 0;
    while (i < len && line[i] == ' ') {
        i++;
    }
    if (i + 5 <= len && !memcmp(line + i, "push ", 5)) {
        *is_push = true;
        i += 5;
    } else if (i + 4 <= len && !memcmp(line + i, "pop ", 4)) {
        *is_push = false;
        i += 4;
    } else {
        return false;
    }
    int j = 0;
    while (i < len && line[i] != ' ' && line[i] != '\n') {
        if (j >= 15) {
            return false;
        }
        char c = line[i];
        if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9')) {
            return false;
        }
        reg[j++] = c;
        i++;
    }
    while (i < len && line[i] == ' ') {
        i++;
    }
    if (i != len || j == 0) {
        return false;
    }
    reg[j] = '\0';
    // 対象は64ビット汎用レジスタだけに限定する（Luna レビュー P2:
    // トークンの形だけでは esp や sp のような別幅・スタックポイン
    // タの別名を排除できないため、許可リストで照合する。rsp はス
    // タックポインタそのものなので含めない）
    return is_gp64_without_rsp(reg, j);
}

static bool line_is(const char* line, int len, const char* text) {
    int tl = (int)strlen(text);
    return len == tl && !memcmp(line, text, tl);
}

// ---- step 133: `mov rax, <imm>` + `push rax` → `push <imm>` ----
//
// リテラルの push は、生成モデルでは「左辺の値を rax に入れて退避」
// の形で現れる。push の後ろでは rax は次の部分式の作業レジスタに
// 戻るため、rax の即値を直接 push しても観測は変わらない。ただし
// それは「push の後ろで、rax が読まれる前に必ず上書きされる」場合
// に限るので、後続の行を走査して確認できた場合だけ置き換える。
// ラベル（別経路の合流点）・ジャンプ・ret・call・rax を読む行に
// 当たったら諦める（call が中止条件の理由は rax_clobbered_before_read
// のコメント参照）。push の即値は32ビット符号拡張なので、即値が
// 32ビットに収まる場合だけが対象

// (line, len) の範囲に "rax" の部分文字列があるか
static bool range_mentions_rax(const char* line, int len) {
    for (int i = 0; i + 3 <= len; i++) {
        if (!memcmp(line + i, "rax", 3)) {
            return true;
        }
    }
    return false;
}

// 行が `mov rax, <整数>` だけなら true を返し、即値テキストを返す
static bool parse_mov_rax_imm(const char* line, int len, char* imm) {
    if (len <= 9 || memcmp(line, "mov rax, ", 9)) {
        return false;
    }
    int i = 9;
    int j = 0;
    if (i < len && line[i] == '-') {
        imm[j++] = '-';
        i++;
    }
    bool any_digit = false;
    while (i < len && line[i] >= '0' && line[i] <= '9') {
        if (j >= 24) {
            return false;
        }
        imm[j++] = line[i++];
        any_digit = true;
    }
    if (!any_digit || i != len) {
        return false;
    }
    imm[j] = '\0';
    // strtol は範囲外を LONG_MAX / LONG_MIN に丸めるので、32ビット
    // に収まらないもの（丸められたものを含む）は弾ける
    long v = strtol(imm, NULL, 10);
    return v >= INT32_MIN && v <= INT32_MAX;
}

// p 以降の行を走査し、rax が「読まれる前に上書きされる」ことが
// 確実なら true を返す
static bool rax_clobbered_before_read(const char* p) {
    for (int n = 0; n < 256; n++) {
        if (!*p) {
            return false;
        }
        const char* nl = strchr(p, '\n');
        int len = nl ? (int)(nl - p) : (int)strlen(p);
        if (len == 0) {
            return false;
        }
        // ラベル定義とディレクティブ: 別経路が合流し得るので中止
        if (p[len - 1] == ':' || p[0] == '.') {
            return false;
        }
        // ジャンプと ret: 制御が移るので中止
        if (p[0] == 'j' || line_is(p, len, "ret")) {
            return false;
        }
        // call は中止する。caller-saved は「壊してよい」であって
        // 「必ず壊す」ではないため、rax を保存する被呼び出し（空に
        // 近い void 関数など）を挟むと、変換後の rax 読みが変換前と
        // 違う値を観測し得る。可変長呼び出しでは直前に mov rax, 0
        // が出るので、その場合は先にそちらで検出される
        if (len > 5 && !memcmp(p, "call ", 5)) {
            return false;
        }
        // rax への単純な書き込み（オペランドが rax を読まない形）
        if (len > 9 && !memcmp(p, "mov rax, ", 9)
                && !range_mentions_rax(p + 9, len - 9)) {
            return true;
        }
        if (line_is(p, len, "xor rax, rax")) {
            return true;
        }
        {
            bool is_push;
            char reg[16];
            if (parse_push_pop(p, len, &is_push, reg) && !is_push
                    && !strcmp(reg, "rax")) {
                return true;
            }
        }
        // それ以外で rax に触れる行は読みの可能性があるので中止
        if (range_mentions_rax(p, len)) {
            return false;
        }
        p = nl ? nl + 1 : p + len;
    }
    return false;
}

static bool is_peephole_mov_reg(const char* reg, int len) {
    return is_gp64_without_rsp(reg, len)
        && !(len == 3 && !memcmp(reg, "rbp", 3));
}

// step 223: 生成書式の mov で使う整数リテラルと64ビット汎用レジスタ。
static bool is_dead_mov_source(const char* operand, int len) {
    if (len == 0) {
        return false;
    }
    if (operand[0] == 'r') {
        return is_peephole_mov_reg(operand, len);
    }
    int i = operand[0] == '-';
    if (i == len) {
        return false;
    }
    for (; i < len; i++) {
        if (operand[i] < '0' || operand[i] > '9') {
            return false;
        }
    }
    return true;
}

static bool mov_overwritten_on_next_line(const char* line, int len,
                                         const char* next) {
    if (len < 9 || memcmp(line, "mov ", 4)) {
        return false;
    }
    const char* dest = line + 4;
    const char* comma = memchr(dest, ',', len - 4);
    if (!comma) {
        return false;
    }
    int dest_len = comma - dest;
    int prefix_len = comma - line + 2;
    if (prefix_len >= len || comma[1] != ' '
            || !is_peephole_mov_reg(dest, dest_len)
            || !is_dead_mov_source(line + prefix_len, len - prefix_len)
            || strncmp(line, next, prefix_len)) {
        return false;
    }
    const char* source = next + prefix_len;
    int source_len = strcspn(source, "\n");
    return is_dead_mov_source(source, source_len)
        && (source_len != dest_len || memcmp(source, dest, dest_len));
}

// step 224: mov A, B の後も B は元の値を保持する。
static bool mov_reverses_previous_line(const char* line, int len,
                                       const char* previous, int previous_len) {
    if (len < 10 || len != previous_len || memcmp(line, "mov ", 4)
            || memcmp(previous, "mov ", 4)) {
        return false;
    }
    const char* dest = line + 4;
    const char* comma = memchr(dest, ',', len - 4);
    if (!comma || line + len - comma <= 2 || comma[1] != ' ') {
        return false;
    }
    const char* source = comma + 2;
    int dest_len = comma - dest;
    int source_len = line + len - source;
    const char* previous_dest = previous + 4;
    return !memcmp(previous_dest, source, source_len)
        && !memcmp(previous_dest + source_len, ", ", 2)
        && !memcmp(previous_dest + source_len + 2, dest, dest_len)
        && is_peephole_mov_reg(dest, dest_len)
        && is_peephole_mov_reg(source, source_len);
}

// push/pop から生成された mov も、後処理後の隣接行として調べる。
static void remove_redundant_movs(char* asm_text) {
    bool in_text = false;
    char* out = asm_text;
    const char* previous = asm_text;
    int previous_len = 0;
    for (const char* line = asm_text; *line;) {
        int len = strcspn(line, "\n");
        const char* next = line + len + (line[len] == '\n');
        if (line_is(line, len, ".text")) {
            in_text = true;
        } else if (line_is(line, len, ".data") || line_is(line, len, ".bss")
                   || (len >= 8 && !memcmp(line, ".section", 8))) {
            in_text = false;
        }
        if (!(in_text && (mov_overwritten_on_next_line(line, len, next)
                          || mov_reverses_previous_line(line, len,
                                                        previous, previous_len)))) {
            previous = out;
            previous_len = len;
            memmove(out, line, next - line);
            out += next - line;
        }
        line = next;
    }
    *out = '\0';
}

char* peephole_asm(char* src) {
    int cap = (int)strlen(src) + 64;
    char* out = malloc(cap);
    int out_len = 0;
    bool in_text = false;
    // 保留中の push 行（次の行と組み合わせる候補）
    bool has_pending = false;
    char pending[64];
    int pending_len = 0;
    char pending_reg[16];
    const char* p = src;
    while (*p) {
        const char* nl = strchr(p, '\n');
        int len = nl ? (int)(nl - p) : (int)strlen(p);
        bool is_push = false;
        char reg[16];
        bool is_pp = in_text && parse_push_pop(p, len, &is_push, reg);
        if (is_pp && !is_push && has_pending) {
            // 直前の push と組にする
            if (!strcmp(reg, pending_reg)) {
                // push R / pop R: 両方消す
                has_pending = false;
            } else {
                // push R1 / pop R2: mov R2, R1 の1行にする
                out_len += snprintf(out + out_len, cap - out_len,
                                    "mov %s, %s\n", reg, pending_reg);
                has_pending = false;
            }
            p += len + (nl ? 1 : 0);
            continue;
        }
        if (has_pending) {
            // 組にできなかったので保留していた push を先に出す
            memcpy(out + out_len, pending, pending_len);
            out_len += pending_len;
            out[out_len++] = '\n';
            has_pending = false;
        }
        if (line_is(p, len, ".text")) {
            in_text = true;
        } else if (line_is(p, len, ".data") || line_is(p, len, ".bss")
                   || (len >= 8 && !memcmp(p, ".section", 8))) {
            in_text = false;
        }
        if (in_text) {
            // step 133: `mov rax, <imm>` の直後が `push rax` で、その
            // 後ろで rax が読まれる前に上書きされることが確認でき
            // れば、`push <imm>` の1行に畳む
            char imm[32];
            if (parse_mov_rax_imm(p, len, imm) && nl) {
                const char* np = nl + 1;
                const char* nnl = strchr(np, '\n');
                int nlen = nnl ? (int)(nnl - np) : (int)strlen(np);
                bool npush;
                char nreg[16];
                // push の直後が pop rax なら、既存の push/pop 相殺
                // （mov だけが残る）が勝るので、そちらに譲る
                bool next_is_pop_rax = false;
                if (nnl) {
                    const char* ap = nnl + 1;
                    const char* anl = strchr(ap, '\n');
                    int alen = anl ? (int)(anl - ap) : (int)strlen(ap);
                    bool apush;
                    char areg[16];
                    if (parse_push_pop(ap, alen, &apush, areg) && !apush
                            && !strcmp(areg, "rax")) {
                        next_is_pop_rax = true;
                    }
                }
                if (!next_is_pop_rax
                        && parse_push_pop(np, nlen, &npush, nreg) && npush
                        && !strcmp(nreg, "rax")
                        && rax_clobbered_before_read(nnl ? nnl + 1 : np + nlen)) {
                    out_len += snprintf(out + out_len, cap - out_len,
                                        "push %s\n", imm);
                    p = nnl ? nnl + 1 : np + nlen;
                    continue;
                }
            }
        }
        if (is_pp && is_push) {
            // 次の行との組み合わせに備えて保留する
            memcpy(pending, p, len);
            pending_len = len;
            strcpy(pending_reg, reg);
            has_pending = true;
        } else {
            memcpy(out + out_len, p, len);
            out_len += len;
            out[out_len++] = '\n';
        }
        p += len + (nl ? 1 : 0);
    }
    if (has_pending) {
        memcpy(out + out_len, pending, pending_len);
        out_len += pending_len;
        out[out_len++] = '\n';
    }
    out[out_len] = '\0';
    remove_redundant_movs(out);
    return out;
}

// ---- 生成アセンブリのテキスト短縮（step 123） ----
//
// peephole_asm の後段に繋ぐパス。生成テキストへの決定的な
// 書き換えで、アセンブラが受理する意味は変えない。
// step 166: カンマ直後の空白除去はバイト数だけの短縮（行数は
// 変わらない）ため外した。生成コード短縮の方針は行数基準。

// ラベル短縮: ファイル内で定義されているラベルを短い名前へ付け
// 替える。定義（行頭の `<名前>:` ）を集めて対応表を作り、参照は
// シンボル全体が一致するトークンだけを置換する（接頭辞の重なり
// では誤置換しない）。付け替え先の形:
//   - `.` で始まる名前（関数内の局所ラベル）→ `.L<番号>`。ドット
//     を保つのは、GAS / NASM ともドット付きを「直前の非局所ラベ
//     ルに属する局所ラベル」と解釈するためで、元が局所ラベルな
//     ら意味もそのまま保たれる
//   - それ以外 → `L<番号>`
// 付け替えないもの:
//   - `main`（入口）と、`.global` で宣言されている名前（外部との
//     インタフェースなので元の名前を保つ）
//   - `__rt_spell_` で始まる名前（実行時ヘルパ。生成物の観測点と
//     してテストや診断が名前で参照する）
//   - `spell_g_` で始まる名前（グローバル変数。ソースとの対応を
//     保つ。テストも名前で参照する）
// 定義されていない名前（malloc 等の extern）は定義集合に入らない
// ので自動的に対象外になる。生成する名前は、テキストに現れる名前
// （定義済みラベルと、参照だけが存在する extern 等の両方）の中に
// 同名があればその番号を飛ばして衝突を避ける。
//
// 置換はトークン単位で、`.quad <ラベル> + 16` のような式の中の
// 参照にも追随する。引用符の中は触らない（カンマ除去と同じ扱い）。

// 可変長バッファへの追加（ラベル短縮の出力組み立て用）
static void buf_append(char** buf, int* len, int* cap, const char* s, int n) {
    if (*len + n + 1 > *cap) {
        while (*len + n + 1 > *cap) {
            *cap *= 2;
        }
        *buf = realloc(*buf, *cap);
    }
    memcpy(*buf + *len, s, n);
    *len += n;
}

// GAS のシンボル文字（英字・数字・_ . $。先頭は数字不可）
static bool is_symbol_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
        || c == '_' || c == '.' || c == '$';
}

static bool is_symbol_char(char c) {
    return is_symbol_start(c) || (c >= '0' && c <= '9');
}

typedef struct {
    const char* name;  // src 内を指す
    int len;
    bool removable;   // 単独行の局所ラベル定義で、参照が未検出
    char newname[24];  // 付け替え先（付け替えないものは空）
} LabelDef;

static unsigned label_hash(const char* s, int len) {
    unsigned h = 5381;
    for (int i = 0; i < len; i++) {
        h = h * 33 + (unsigned char)s[i];
    }
    return h;
}

static LabelDef* find_label_def(LabelDef* defs, const int* htable, int hcap,
                                const char* name, int len) {
    unsigned h = label_hash(name, len) & (hcap - 1);
    while (htable[h]) {
        LabelDef* def = &defs[htable[h] - 1];
        if (def->len == len && !memcmp(def->name, name, len)) {
            return def;
        }
        h = (h + 1) & (hcap - 1);
    }
    return NULL;
}

char* asm_shorten_labels(char* src) {
    int n = (int)strlen(src);
    // 第1パス: `.global` の名前と、ラベル定義を集める
    LabelDef* defs = NULL;
    int ndefs = 0, defs_cap = 0;
    const char** globals = NULL;
    int nglobals = 0, globals_cap = 0;
    for (int i = 0; i < n;) {
        int eol = i;
        while (eol < n && src[eol] != '\n') {
            eol++;
        }
        int len = eol - i;
        const char* line = src + i;
        if (len > 8 && !memcmp(line, ".global ", 8)) {
            if (nglobals == globals_cap) {
                globals_cap = globals_cap ? globals_cap * 2 : 16;
                globals = realloc(globals, globals_cap * sizeof(char*));
            }
            globals[nglobals++] = line + 8;
            // 名前の長さは行末まで（`.global <名前>` の形しか出ない）
            i = eol + 1;
            continue;
        }
        if (len >= 2 && is_symbol_start(line[0])) {
            int j = 1;
            while (j < len && is_symbol_char(line[j])) {
                j++;
            }
            if (j < len && line[j] == ':' && (j + 1 == len || line[j + 1] == ' ')) {
                if (ndefs == defs_cap) {
                    defs_cap = defs_cap ? defs_cap * 2 : 256;
                    defs = realloc(defs, defs_cap * sizeof(LabelDef));
                }
                defs[ndefs].name = line;
                defs[ndefs].len = j;
                defs[ndefs].removable = j + 1 == len && line[0] == '.';
                defs[ndefs].newname[0] = '\0';
                ndefs++;
            }
        }
        i = eol + 1;
    }
    // `.global` の名前の長さ（上の収集では行頭ポインタだけ覚えた
    // ので、ここで名前部分の長さを求めておく）
    int* global_lens = malloc((nglobals ? nglobals : 1) * sizeof(int));
    for (int g = 0; g < nglobals; g++) {
        int l = 0;
        while (is_symbol_char(globals[g][l])) {
            l++;
        }
        global_lens[g] = l;
    }
    // 付け替え表（ハッシュ: 名前 → defs の添字 + 1、0 は無し。
    // 容量は定義数の4倍以上の2の冪にして、埋まり切らないように）
    int hcap = 1024;
    while (hcap < (ndefs + 1) * 4) {
        hcap *= 2;
    }
    int* htable = calloc(hcap, sizeof(int));
    for (int d = 0; d < ndefs; d++) {
        unsigned h = label_hash(defs[d].name, defs[d].len) & (hcap - 1);
        while (htable[h]) {
            h = (h + 1) & (hcap - 1);
        }
        htable[h] = d + 1;
    }
    // テキストに現れる全シンボルトークンの集合。付け替え候補が、
    // 定義されていない参照名（extern 等）と衝突してそちらを取り
    // 込んでしまう事故を防ぐため、候補の予約名として使う
    const char** used_names = NULL;
    int* used_lens = NULL;
    int nused = 0, used_cap = 0;
    {
        bool q = false;
        for (int i = 0; i < n;) {
            char c = src[i];
            if (c == '\n') {
                q = false;
                i++;
                continue;
            }
            if (q && c == '\\' && i + 1 < n) {
                i += 2;
                continue;
            }
            if (c == '"') {
                q = !q;
                i++;
                continue;
            }
            if (!q && is_symbol_start(c)) {
                int j = i + 1;
                while (j < n && is_symbol_char(src[j])) {
                    j++;
                }
                // step 212: アドレス式やデータ式も含む全シンボル参照と、
                // 同名の重複定義がある場合はラベルを残す。
                if (c == '.') {
                    LabelDef* def = find_label_def(defs, htable, hcap, src + i, j - i);
                    if (def && def->name != src + i) {
                        def->removable = false;
                    }
                }
                if (nused == used_cap) {
                    used_cap = used_cap ? used_cap * 2 : 1024;
                    used_names = realloc(used_names, used_cap * sizeof(char*));
                    used_lens = realloc(used_lens, used_cap * sizeof(int));
                }
                used_names[nused] = src + i;
                used_lens[nused] = j - i;
                nused++;
                i = j;
                continue;
            }
            i++;
        }
    }
    int ucap = 1024;
    while (ucap < (nused + 1) * 4) {
        ucap *= 2;
    }
    int* utable = calloc(ucap, sizeof(int));
    for (int t = 0; t < nused; t++) {
        unsigned h = label_hash(used_names[t], used_lens[t]) & (ucap - 1);
        bool dup = false;
        while (utable[h]) {
            if (used_lens[utable[h] - 1] == used_lens[t]
                    && !memcmp(used_names[utable[h] - 1], used_names[t], used_lens[t])) {
                dup = true;
                break;
            }
            h = (h + 1) & (ucap - 1);
        }
        if (!dup) {
            utable[h] = t + 1;
        }
    }
    // 番号の割り当て: main・.global 名・__rt_spell_・spell_g_ は
    // 付け替えない。候補の名前が定義済みラベルの中に既にあれば、
    // その番号は飛ばす
    int next_no = 1;
    for (int d = 0; d < ndefs; d++) {
        if (defs[d].len == 4 && !memcmp(defs[d].name, "main", 4)) {
            continue;
        }
        if ((defs[d].len >= 11 && !memcmp(defs[d].name, "__rt_spell_", 11))
                || (defs[d].len >= 8 && !memcmp(defs[d].name, "spell_g_", 8))) {
            continue;
        }
        bool excluded = false;
        for (int g = 0; g < nglobals && !excluded; g++) {
            excluded = global_lens[g] == defs[d].len
                && !memcmp(globals[g], defs[d].name, defs[d].len);
        }
        if (excluded) {
            continue;
        }
        // 同名の定義が既に付け替え済みなら、それに揃える（定義の
        // 重複は現行の出力でもアセンブルできないが、付け替えで
        // 定義と参照がずれる事故だけは避ける）
        {
            unsigned h = label_hash(defs[d].name, defs[d].len) & (hcap - 1);
            while (htable[h]) {
                LabelDef* o = &defs[htable[h] - 1];
                if (o->len == defs[d].len && !memcmp(o->name, defs[d].name, defs[d].len)) {
                    if (o != &defs[d] && o->newname[0]) {
                        memcpy(defs[d].newname, o->newname, strlen(o->newname) + 1);
                    }
                    break;
                }
                h = (h + 1) & (hcap - 1);
            }
            if (defs[d].newname[0]) {
                continue;
            }
        }
        for (;;) {
            char cand[24];
            // 局所ラベル（`.` 始まり）はドットを保って `.L<番号>`、
            // それ以外は `L<番号>` にする
            int clen = defs[d].name[0] == '.'
                ? snprintf(cand, sizeof(cand), ".L%d", next_no)
                : snprintf(cand, sizeof(cand), "L%d", next_no);
            unsigned h = label_hash(cand, clen) & (hcap - 1);
            bool clash = false;
            while (htable[h]) {
                LabelDef* o = &defs[htable[h] - 1];
                if (o->len == clen && !memcmp(o->name, cand, clen)) {
                    clash = true;
                    break;
                }
                h = (h + 1) & (hcap - 1);
            }
            if (!clash) {
                // 参照だけが存在する名前（extern 等）とも衝突
                // させない
                unsigned uh = label_hash(cand, clen) & (ucap - 1);
                while (utable[uh]) {
                    if (used_lens[utable[uh] - 1] == clen
                            && !memcmp(used_names[utable[uh] - 1], cand, clen)) {
                        clash = true;
                        break;
                    }
                    uh = (uh + 1) & (ucap - 1);
                }
            }
            if (!clash) {
                memcpy(defs[d].newname, cand, clen + 1);
                next_no++;
                break;
            }
            next_no++;
        }
    }
    // 第2パス: トークン単位で置換しながら出力する（出力が入力より
    // 長くなる場合に備えて可変長バッファで組み立てる）
    int ocap = n + 64;
    char* out = malloc(ocap);
    int o = 0;
    bool in_quote = false;
    for (int i = 0; i < n;) {
        char c = src[i];
        if (c == '\n') {
            in_quote = false;
            buf_append(&out, &o, &ocap, &c, 1);
            i++;
            continue;
        }
        if (in_quote && c == '\\' && i + 1 < n) {
            buf_append(&out, &o, &ocap, src + i, 2);
            i += 2;
            continue;
        }
        if (c == '"') {
            in_quote = !in_quote;
            buf_append(&out, &o, &ocap, &c, 1);
            i++;
            continue;
        }
        if (!in_quote && c >= '0' && c <= '9') {
            // 数値リテラル（10進・0x形）は丸ごと写す。`0x1F` の
            // `x1F` 部分をシンボルとして誤って付け替えないため
            int j = i + 1;
            while (j < n && is_symbol_char(src[j])) {
                j++;
            }
            buf_append(&out, &o, &ocap, src + i, j - i);
            i = j;
            continue;
        }
        if (!in_quote && is_symbol_start(c)) {
            int j = i + 1;
            while (j < n && is_symbol_char(src[j])) {
                j++;
            }
            int tlen = j - i;
            LabelDef* def = find_label_def(defs, htable, hcap, src + i, tlen);
            if (def && def->removable && def->name == src + i && def->newname[0] == '.') {
                // 短縮名が .L<数字> になる定義を落とし、残る番号を保つ。
                i = j + 1;  // コロン
                if (i < n) {
                    i++;    // 改行
                }
                continue;
            }
            if (def && def->newname[0]) {
                buf_append(&out, &o, &ocap, def->newname, (int)strlen(def->newname));
            } else {
                buf_append(&out, &o, &ocap, src + i, tlen);
            }
            i = j;
            continue;
        }
        buf_append(&out, &o, &ocap, &c, 1);
        i++;
    }
    out[o] = '\0';
    free(defs);
    free(globals);
    free(global_lens);
    free(htable);
    free(used_names);
    free(used_lens);
    free(utable);
    return out;
}

// インデント復活（step 165）: 命令行とデータ定義（.zero / .byte /
// .quad）の行頭に2スペースを付ける。ラベル定義（空白を含まず
// `:` で終わる行）とセクション系ディレクティブ（.text / .data /
// .bss / .global / .balign / .intel_syntax / .section 等、上記
// データ定義以外のドット始まり行）は行頭のまま。空行と、既に
// 字下げされている行（min/max の cmov が該当）もそのまま。
// step 122 で字句圧縮として外した様式の復元で、生成コードの
// 短縮で減らしたいのはバイト数ではなく行数という先輩の方針に
// よる。行数は変わらない。ラベル短縮の後段に置くことで、前段
// パスの行頭前提（ラベル定義・.text 等の検出）を壊さない
char* asm_add_indent(char* src) {
    int n = (int)strlen(src);
    // 全行が字下げ対象でも増分は行数×2以下。行数は改行数+1以下
    int lines = 1;
    for (int i = 0; i < n; i++) {
        if (src[i] == '\n') {
            lines++;
        }
    }
    char* out = malloc(n + 2 * lines + 1);
    int o = 0;
    const char* p = src;
    while (*p) {
        const char* nl = strchr(p, '\n');
        int len = nl ? (int)(nl - p) : (int)strlen(p);
        bool indent = len > 0 && p[0] != ' ' && p[0] != '\t';
        if (indent && p[len - 1] == ':'
                && !memchr(p, ' ', len) && !memchr(p, '\t', len)) {
            indent = false;  // ラベル定義
        }
        if (indent && p[0] == '.') {
            // データ定義だけ字下げし、それ以外のドット始まり
            // （セクション系ディレクティブ）は行頭に置く
            bool data = (len > 5 && !memcmp(p, ".zero", 5) && p[5] == ' ')
                || (len > 5 && !memcmp(p, ".byte", 5) && p[5] == ' ')
                || (len > 5 && !memcmp(p, ".quad", 5) && p[5] == ' ');
            indent = data;
        }
        if (indent) {
            out[o++] = ' ';
            out[o++] = ' ';
        }
        memcpy(out + o, p, len);
        o += len;
        if (nl) {
            out[o++] = '\n';
            p = nl + 1;
        } else {
            p += len;
        }
    }
    out[o] = '\0';
    return out;
}

// ---- 関数ごとの出力 ----

// 文の直後に素抜ける経路がないかを保守的に判定する。
// 関数の暗黙エピローグの判定では、ループからの脱出は数えない。
// ループ文自体は素抜け得るとする。
static bool stmt_ends_path(Node* node, bool include_loop_exits) {
    if (!node) {
        return false;
    }
    switch (node->kind) {
        case ND_RETURN:
            return true;
        case ND_BREAK:
        case ND_CONTINUE:
            return include_loop_exits;
        case ND_FUNCALL:
            // 組み込みとして解決された exit 呼び出しは戻らない
            // （step 138）。利用者定義の exit は builtin が立たない
            // 通常の呼び出しなので、ここには入らない
            return node->builtin == BUILTIN_EXIT;
        case ND_BLOCK:
            for (Node* s = node->body; s; s = s->next) {
                if (stmt_ends_path(s, include_loop_exits)) {
                    return true;
                }
            }
            return false;
        case ND_IF:
            return node->els && stmt_ends_path(node->then, include_loop_exits)
                && stmt_ends_path(node->els, include_loop_exits);
        default:
            return false;
    }
}

static void emit_str_literals(int nlits) {
    // 文字列リテラルの共有インスタンス（step 104）: リテラルごとに
    // [char] のバッキング（容量・長さのヘッダ＋バイト列）と、それを
    // 指す str インスタンス（フィールドは _chars 1つだけなので、
    // 実体はポインタ1つ）を静的に置く。どのコードより先に使える
    // よう、データとして置くだけで初期化コードは要らない
    bool has_data = false;
    for (int id = 1; id <= nlits; id++) {
        if (!cg_used_str_lits[id]) {
            continue;
        }
        if (!has_data) {
            printf(".data\n");
            has_data = true;
        }
        char* bytes;
        int len;
        str_lit_get(id, &bytes, &len);
        printf(".balign %d\n", layout_word_bytes());
        printf("__spell_lit_chars_%d:\n", id);
        if (cg_rangesum_active()) {
            // step 164: キャッシュスロット（[char] では常に 0）
            printf(".quad 0\n");
        }
        printf(".quad %d\n", len);
        printf(".quad %d\n", len);
        if (len > 0) {
            printf(".byte ");
            for (int i = 0; i < len; i++) {
                if (i) {
                    printf(", ");
                }
                printf("%d", (unsigned char)bytes[i]);
            }
            printf("\n");
        }
        printf(".balign %d\n", layout_word_bytes());
        printf("__spell_lit_%d:\n", id);
        printf(".quad __spell_lit_chars_%d + %d\n", id, layout_array_header_bytes());
    }
}

static const char* leaf_param_reg(const Function* fn, const Node* node) {
    if (!node || node->kind != ND_LVAR || !node->type || node->type->kind != TY_INT
            || node->move_read || node->gen_clear_off) {
        return NULL;
    }
    int index = layout_param_index(node->offset);
    if (index < 0 || index >= fn->nparams || node->offset != layout_param_offset(index)) {
        return NULL;
    }
    return arg_regs[index];
}

// step 189: 単一 return の整数葉関数は、引数レジスタから rax に
// 直接結果を作る。適用可否を全て確認してから命令を出力する。
static bool emit_frameless_leaf(const Function* fn) {
    const Node* ret = fn->body;
    if (spell_debug_mode || fn->klass || fn->is_lambda
            || (fn->len == 4 && !memcmp(fn->name, "main", 4))
            || (fn->len >= 8 && !memcmp(fn->name, "__spell_", 8))
            || !fn->return_type || fn->return_type->kind != TY_INT
            || fn->drop_vars || fn->gen_flags || fn->inline_locals
            || fn->stack_size != layout_param_area_bytes(fn->nparams)
            || !ret || ret->next || ret->kind != ND_RETURN || ret->ret_move_offset) {
        return false;
    }
    for (int i = 0; i < fn->nparams; i++) {
        if (fn->param_borrow[i] != BORROW_NONE
                || !fn->param_types[i] || fn->param_types[i]->kind != TY_INT) {
            return false;
        }
    }

    const Node* value = ret->left_child;
    if (!value || !value->type || value->type->kind != TY_INT) {
        return false;
    }
    const char* reg = leaf_param_reg(fn, value);
    if (reg) {
        printf("mov rax, %s\n", reg);
    } else if (value->kind == ND_NUM) {
        printf("mov rax, %ld\n", value->val);
    } else if (value->kind == ND_BINOP) {
        const char* left = leaf_param_reg(fn, value->left_child);
        const char* right = leaf_param_reg(fn, value->right_child);
        if (!left || !right) {
            return false;
        }
        switch (value->op.binop) {
            case OP_ADD:
                printf("lea rax, [%s + %s]\n", left, right);
                break;
            case OP_SUB:
            case OP_MUL:
            case OP_BITAND:
            case OP_BITOR:
            case OP_BITXOR:
                printf("mov rax, %s\n", left);
                emit_binop_operand(value->op.binop, right, false);
                break;
            default:
                return false;
        }
    } else {
        return false;
    }
    printf("ret\n");
    return true;
}

void codegen(Function* prog) {
    // 到達性の走査で融合 f-string 用の "0" が登録されることがある。
    Node* prelude_body = mark_reachable(prog);
    // step 179: 到達可能な関数の生成時に、実際に出力した参照を記録する。
    // AST の別走査では、コード生成が辿る補助ノードも拾う必要がある。
    int nlits = str_lit_total();
    cg_used_str_lits = calloc((size_t)nlits + 1, sizeof(*cg_used_str_lits));
    if (!cg_used_str_lits) {
        error_plain("文字列リテラルの使用状況を記録できませんでした");
    }
    // debug モードのエラー地点はコンパイルごとに作り直す（step 142）
    cg_dbg_sites = NULL;
    cg_dbg_sites_tail = NULL;
    cg_dbg_nsites = 0;
    if (!cg_used_rangesum) {
        // step 164: 区間和の使用が到達不能な場所だけなら、ヘッダ
        // 拡張も無効化チェックも出さず従来の生成に戻す
        spell_rangesum_used = false;
    }
    // グローバルの昇格（step 113）: プログラム全体のアクセス元を
    // 先に確定させる（analyze_regalloc が関数ごとに引く）
    analyze_global_promotion(prog);
    if (prelude_body) {
        // 昇格の解析が初期化をアクセス元として数えた後、不要な文だけを外す。
        Node** link = &prelude_body->body;
        while (*link) {
            int i = std_init_index(*link);
            if (unused_std_global(i) && *link == cg_std_globals[i].init) {
                *link = (*link)->next;
            } else {
                link = &(*link)->next;
            }
        }
    }
    bool has_init = false;
    bool has_prelude_init = false;
    for (Function* fn = prog; fn; fn = fn->next) {
        if (fn->len == 12 && !memcmp(fn->name, "__spell_init", 12)) {
            has_init = true;
        }
        if (fn->len == 20 && !memcmp(fn->name, "__spell_prelude_init", 20)) {
            has_prelude_init = true;
        }
    }
    printf(".bss\n");
    printf("__spell_argc:\n");
    printf(".zero %d\n", layout_word_bytes());
    printf("__spell_argv:\n");
    printf(".zero %d\n", layout_word_bytes());
    printf("__spell_io_status:\n");
    printf(".zero %d\n", layout_word_bytes());
    if (tuple_alloc_count_enabled()) {
        printf("__spell_tuple_alloc_counts:\n");
        printf(".zero %d\n", TUPLE_ALLOC_CATEGORY_COUNT * layout_word_bytes());
        printf("__spell_tuple_alloc_category:\n");
        printf(".zero %d\n", layout_word_bytes());
        printf("__spell_tuple_alloc_registered:\n");
        printf(".zero %d\n", layout_word_bytes());
    }
    if (has_prelude_init) {
        // __spell_prelude_init の冪等化ガード用フラグ（step 104 修正）
        printf("__spell_prelude_init_done:\n");
        printf(".zero %d\n", layout_word_bytes());
    }
    if (globals) {
        for (LVar* var = globals; var; var = var->next) {
            if (unused_std_global(std_global_index(var->name, var->len))) {
                continue;
            }
            Node probe;
            memset(&probe, 0, sizeof(probe));
            probe.name = var->name;
            probe.len = var->len;
            Type* gt = find_global_type(&probe);
            int gbytes = global_tuple_inline(&probe)
                ? type_layout_at(gt, LAYOUT_PLACE_GLOBAL).storage_bytes : layout_word_bytes();
            print_global_label(var->len, var->name);
            printf(":\n");
            printf(".zero %d\n", gbytes);
        }
    }
    printf(".text\n");
    while (prog) {
        if (prog->klass && prog->klass->tparam_count > 0) {
            prog = prog->next;
            continue;
        }
        if (!prog->reachable) {
            prog = prog->next;
            continue;
        }
        printf(".global ");
        print_func_label_fn(prog);
        printf("\n");
        print_func_label_fn(prog);
        printf(":\n");
        if (emit_frameless_leaf(prog)) {
            prog = prog->next;
            continue;
        }
        if (prog->len == 20 && !memcmp(prog->name, "__spell_prelude_init", 20)) {
            // 冪等化ガード（step 104 修正）: 2回目以降の呼び出しでは
            // prelude のグローバル（__char_strs 等）を初期化し直さず
            // 即座に戻る。フラグは本体より先に立てる（初期化の途中
            // で再入しても止まる）。プロローグより前に置くため、
            // スタックは呼び出し時のまま（ret でそのまま戻れる）
            printf("cmp qword ptr [rip + __spell_prelude_init_done], 0\n");
            printf("je .Lspell_prelude_init_run\n");
            printf("ret\n");
            printf(".Lspell_prelude_init_run:\n");
            printf("mov qword ptr [rip + __spell_prelude_init_done], 1\n");
        }
        if (!prog->klass && prog->len == 4 && memcmp(prog->name, "main", 4) == 0) {
            // プロセスの入口: argc（rdi）と argv（rsi）を、プリミティブが
            // 読めるよう .bss へ退避する。引数レジスタはこの後も書き換え
            // られるため、プロローグより前に置く
            printf("mov [rip + __spell_argc], rdi\n");
            printf("mov [rip + __spell_argv], rsi\n");
        }
        cg_current_fn = prog;
        // ブロックスコープの解放の積み重ねは関数ごとに作り直す
        // （step 102）
        cg_scopes = NULL;
        cg_scope_depth = 0;
        cg_loops = NULL;
        // レジスタ割り当て（step 111）: 本体の生成前に決める。退避
        // スロットはフレームの末尾（stack_size の後ろ）に取る。
        // 退避領域は16バイト単位に切り上げる: フレームを8バイトだけ
        // 伸ばすと呼び出し位置のスタック整列のパリティが反転し、
        // 呼び出しの多い関数で大きく遅くなる（fib で実測）
        int frame_end = analyze_regalloc(prog);
        // step 128: 深度カウンタの種（関数入口では戻りアドレス分で 1）
        stack_depth = 1;
        emit_push("rbp");
        printf("mov rbp, rsp\n");
        // step 129: フレームは16バイト単位に切り上げる。スロットの
        // rbp 相対オフセットは変わらない（余りはフレームの底に
        // できる）ため安全で、文位置（一時 push が無い地点）での
        // 呼び出しは全て整列側（stack_depth 偶数）に寄る
        int frame_size = layout_align_frame_bytes(frame_end);
        emit_sub_rsp(frame_size);
        for (int i = 0; i < cg_nregvars; i++) {
            printf("mov [rbp-%d], %s\n", cg_regvars[i].save_offset,
                cg_alloc_reg_names[cg_regvars[i].reg]);
        }
        current_env_offset = prog->is_lambda ? prog->env_offset : 0;
        if (prog->is_lambda) {
            // 隠し引数（r10）の環境ポインタをフレームへ退避する
            printf("mov [rbp-%d], r10\n", prog->env_offset);
            if (prog->local_def_self_offset) {
                // 環境の直前にある関数値を再利用し、毎回の再帰で確保し直さない。
                printf("lea rax, [r10 - %d]\n", layout_closure_capture_offset(0));
                printf("mov [rbp-%d], rax\n", prog->local_def_self_offset);
            }
        }
        if (prog->len == 4 && memcmp(prog->name, "main", 4) == 0) {
            if (tuple_alloc_count_enabled()) {
                // 終了時レポートを1回だけ登録する（main の再入でも
                // 二重に報告しない）。分類の初期値は other_copy
                printf("cmp qword ptr [rip + __spell_tuple_alloc_registered], 0\n");
                printf("jne .Lspell_tuple_alloc_registered\n");
                printf("mov qword ptr [rip + __spell_tuple_alloc_registered], 1\n");
                printf("mov qword ptr [rip + __spell_tuple_alloc_category], %d\n",
                    TUPLE_ALLOC_OTHER_COPY);
                printf("lea rdi, [rip + __spell_tuple_alloc_report]\n");
                printf("call atexit\n");
                printf(".Lspell_tuple_alloc_registered:\n");
            }
            // prelude の初期化（step 104）は利用者の初期化より先に
            // 走らせる。prelude のグローバルが、利用者のトップ
            // レベル文から使えるようにするため
            if (has_prelude_init) {
                printf("call __spell_prelude_init\n");
            }
            if (has_init) {
                printf("call __spell_init\n");
            }
        }
        for (int i = 0; i < prog->nparams; i++) {
            printf("mov [rbp-%d], %s\n", layout_param_offset(i), arg_regs[i]);
        }
        // 引数の束縛コピー（step 96）: 配列型の引数は、呼び出し側と
        // 独立な複製をスロットへ戻してから本体に入る。メソッドの
        // self（第0引数）は借用としてコピーしない（sort や append が
        // 受け側そのものを書き換えるため）。型の分からない引数は
        // 深さが決められないのでコピーしない。この時点で引数
        // レジスタは用済みで、実引数の値は全てスロットにある
        for (int i = 0; i < prog->nparams; i++) {
            if (prog->klass && i == 0) {
                continue;
            }
            // 借用引数（step 106）: ro / rw はコピーせず借りる。
            // rw のスロットには呼び出し側のスロットのアドレスが
            // そのまま入っている
            if (prog->param_borrow[i] != BORROW_NONE) {
                continue;
            }
            Type* pt = prog->param_types[i];
            if (!pt || (pt->kind != TY_ARRAY && pt->kind != TY_TUPLE)) {
                continue;
            }
            if (pt->kind == TY_TUPLE && cg_tuple_eligible(pt)) {
                InlineLocal* il = cg_inline_local(layout_param_offset(i));
                if (il) {
                    // step 173: インライン対象タプル引数は呼び出し側の領域から
                    // 自フレームの拡張領域へ成分ワードを写し、スロットへその
                    // アドレスを入れる（ヒープ箱詰めしない）
                    printf("mov rsi, [rbp-%d]\n", layout_param_offset(i));
                    printf("lea rdi, [rbp-%d]\n", il->storage_offset);
                    emit_copy_tuple_words("rdi", "rsi", pt->count, "rax");
                    printf("mov [rbp-%d], rdi\n", layout_param_offset(i));
                    continue;
                }
            }
            printf("mov rdi, [rbp-%d]\n", layout_param_offset(i));
            if (pt->kind == TY_TUPLE) {
                // タプル型の引数（step 157）も値セマンティクス:
                // タプル用ヘルパで複製してスロットへ戻す
                emit_copy_tuple_call(pt, TUPLE_ALLOC_PARAM_COPY);
            } else {
                emit_copy_array_typed_call(pt);
            }
            printf("mov [rbp-%d], rax\n", layout_param_offset(i));
        }
        // Drop（step 101）: ドロップ対象のローカルスロットを 0 で
        // 初期化する。0 は「何も所有していない」で、解放ヘルパは
        // 何もしない。条件付きで束縛される変数でも、束縛前の値が
        // 解放されることはない（ドロップフラグの代わり）。引数の
        // スロットは引数の保存と束縛コピーが済んでいるため触らない
        for (DropVar* dv = prog->drop_vars; dv; dv = dv->next) {
            if (dv->offset > layout_param_area_bytes(prog->nparams) && !reg_name_for_offset(dv->offset)) {
                printf("mov qword ptr [rbp-%d], 0\n", dv->offset);
            }
        }
        // step 125: 所有フラグスロットは 0（所有していない）で始める
        for (GenFlagSlot* gf = prog->gen_flags; gf; gf = gf->next) {
            printf("mov qword ptr [rbp-%d], 0\n", gf->offset);
        }
        // step 162: インラインタプルのローカルは拡張領域を 0 で
        // 初期化し（未初期化読みは (0, 0)）、スロットへその
        // アドレスを入れる。インラインタプル引数は上で複写済み
        for (InlineLocal* il = prog->inline_locals; il; il = il->next) {
            if (cg_local_is_param(il->slot_offset)) {
                continue;
            }
            for (int i = 0; i < il->type->count; i++) {
                printf("mov qword ptr [rbp-%d], 0\n", il->storage_offset - i * layout_word_bytes());
            }
            printf("lea rax, [rbp-%d]\n", il->storage_offset);
            printf("mov [rbp-%d], rax\n", il->slot_offset);
        }
        // レジスタ割り当て（step 111）: 引数はスロットからレジスタへ
        // 移し、ドロップ対象のローカルは 0 で始める。それ以外の
        // ローカルは従来のスロットと同じく未初期化のまま
        for (int i = 0; i < cg_nregvars; i++) {
            if (cg_regvars[i].gname) {
                continue;
            }
            int off = cg_regvars[i].offset;
            const char* r = cg_alloc_reg_names[cg_regvars[i].reg];
            if (off <= layout_param_area_bytes(prog->nparams)) {
                printf("mov %s, [rbp-%d]\n", r, off);
            } else {
                for (DropVar* dv = prog->drop_vars; dv; dv = dv->next) {
                    if (dv->offset == off) {
                        printf("mov %s, 0\n", r);
                        break;
                    }
                }
            }
        }
        // グローバルの昇格（step 113）: 昇格したグローバルは入口で
        // .bss からレジスタへ読み込む。以後の読み書きはレジスタに
        // 対して行い、出口での書き戻しはしない（唯一のアクセス元
        // がこの関数であり、戻った後にその値を読む者はいない）
        for (int i = 0; i < cg_nregvars; i++) {
            if (!cg_regvars[i].gname) {
                continue;
            }
            printf("mov %s, ", cg_alloc_reg_names[cg_regvars[i].reg]);
            print_global_ref(cg_regvars[i].glen, cg_regvars[i].gname);
            printf("\n");
        }
        // step 133: 本体のどこかで必ず関数から戻る文があれば、そこ
        // から先の文も素抜け経路も到達不能なので、素抜け前提の後始
        // 末（終了時ドロップ・main の 0 返し・レジスタ復元・エピ
        // ローグ）は丸ごと出さない。戻り経路側の終了時ドロップは
        // 各 return が gen_rax_return で済ませている
        bool tail_dead = false;
        for (Node* s = prog->body; s; s = s->next) {
            if (stmt_ends_path(s, false)) {
                tail_dead = true;
                break;
            }
        }
        Node* tail = prog->body;
        while (tail) {
            gen_discard(tail);
            tail = tail->next;
        }
        while (loop_invariants) {
            LoopInvariant* plan = loop_invariants;
            loop_invariants = plan->next;
            free(plan);
        }
        while (bounded_mods) {
            BoundedMod* plan = bounded_mods;
            bounded_mods = plan->next;
            free(plan);
        }
        if (!tail_dead && prog->drop_vars) {
            // 末尾まで落ちた場合の終了時ドロップ（step 101）。
            // 戻り値は直後で 0 にするため（step 170）、rax の退避は
            // 要らない
            emit_exit_drops(prog);
        }
        if (!tail_dead) {
            // 末尾まで落ちた場合の戻り値は 0（step 170）。末尾の
            // 式文の値が rax に残って暗黙の戻り値になる形を断つ。
            // 非 void の関数は戻り経路検査で全経路の return が
            // 保証されるため、ここへ落ちるのは void / main / 入口
            // 関数だけだが、生成形は一律に揃える。return 文は独自の
            // エピローグを持つので影響しない
            printf("mov rax, 0\n");
            emit_restore_regs();
            emit_mov_rsp_rbp();
            emit_pop("rbp");
            printf("ret\n");
        }
        prog = prog->next;
    }
    // step 157: インスタンス解放ヘルパが参照するタプル型の
    // フィールドは、コピーヘルパの出力（copy_array の使用判定）
    // より前に登録しておく（解放ヘルパの本体生成時に登録される
    // のでは、コピー側の判定に間に合わないため）
    for (FreeInstClass* f = cg_free_inst_classes; f; f = f->next) {
        for (Field* fld = f->klass->fields; fld; fld = fld->next) {
            if (fld->type && fld->type->kind == TY_TUPLE
                    && !field_tuple_inline(fld)) {
                tuple_helper_id(fld->type);
            }
        }
    }
    emit_runtime_helpers(cg_used_builtins);
    if (cg_fstr_zero_lit) {
        emit_rt_fstr();
    }
    // タプルのコピーヘルパ（step 157）: copy_array を使うことが
    // あるため、その使用判定より前に出す
    emit_rt_tuple_copy_helpers();
    if (cg_used_copy_array) {
        emit_rt_copy_array();
    }
    // step 125: インスタンス解放ヘルパは free_array を呼ぶことが
    // あるため、free_array 本体より先に出す（cg_used_free_array が
    // ここで立つことがある）
    for (FreeInstClass* f = cg_free_inst_classes; f; f = f->next) {
        emit_rt_free_inst(f->klass);
    }
    // タプルの解放ヘルパ（step 157）: free_array を使うことが
    // あるため、その使用判定より前に出す
    emit_rt_tuple_free_helpers();
    if (cg_used_free_array) {
        emit_rt_free_array();
    }
    if (cg_used_rangesum) {
        emit_rt_rangesum();
        if (cg_used_rangesum_disable) {
            emit_rt_rangesum_disable();
        }
    }
    emit_rs_descs();
    if (cg_used_inf_error) {
        if (spell_debug_mode) {
            emit_rt_inf_error_debug();
        } else {
            emit_rt_inf_error();
        }
    }
    if (cg_used_index_error) {
        if (spell_debug_mode) {
            emit_rt_index_error_debug();
        } else {
            emit_rt_index_error();
        }
    }
    if (cg_used_unpack_error) {
        if (spell_debug_mode) {
            emit_rt_unpack_error_debug();
        } else {
            emit_rt_unpack_error();
        }
    }
    if (cg_used_shift_error) {
        if (spell_debug_mode) {
            emit_rt_shift_error_debug();
        } else {
            emit_rt_shift_error();
        }
    }
    if (spell_debug_mode && cg_dbg_sites) {
        emit_dbg_sites();
    }
    if (cg_used_align_error) {
        emit_rt_align_error();
    }
    if (tuple_alloc_count_enabled()) {
        emit_tuple_alloc_report();
    }
    emit_str_literals(nlits);
    free(cg_used_str_lits);
    cg_used_str_lits = NULL;
}
