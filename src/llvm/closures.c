#include <stdlib.h>
#include <string.h>

#include "llvm/closures.h"
#include "typecheck/typecheck_internal.h"

// 解析は「許した使い方だけを安全とみなし、知らない形はすべて危険側に倒す」で書く。
// 見落とした形があっても、最適化が効かなくなるだけで済むようにするため。

// ノードが親のどこに置かれているか
typedef enum {
    USE_OTHER,
    USE_CALLEE, // 関数値の呼び出しで、呼ばれる側
    USE_ARG,    // 呼び出しの引数
    USE_RHS,    // 代入の右辺
    USE_LHS,    // 代入の左辺
    USE_RETURN,
} Use;

// フィールドや引数に流れ込む関数の集まり: 無し / 1つ / 2つ以上か不明
typedef struct {
    Function* fn;
    bool many;
} Targets;

typedef struct {
    Function* fn;
    uint64_t fn_params; // 関数型の引数
    uint64_t noescape;  // そのうち、呼び出しの外へ値が残らないもの
    uint64_t unstable;  // 本体で書き換えうるもの
    bool address_taken; // 関数値として使われる
    Node** vcalls;      // 本体の関数値呼び出し
    int nvcalls, vcall_cap;
    Function** callees; // 直接呼ぶ関数と、関数値を作る関数
    int ncallees, callee_cap;
    int recursive;      // 0: 未計算 / 1: 再帰しない / 2: しうる
} FnInfo;

typedef struct {
    int caller;
    Node* call;
    Function* callee;
} CallSite;

// 呼び出し元の引数 p は、呼び出し先の引数 q が残らないときに限り残らない
typedef struct {
    int caller, p;
    Function* callee;
    int q;
} ParamFlow;

typedef struct {
    int caller;
    Node* call;
    Node* lambda;
    Function* callee;
    int q;
    bool returned; // 呼び出しの値がそのまま戻り値になる
} LambdaArg;

// 変数に束縛したラムダ（ローカル def を含む）
typedef struct {
    int caller, offset;
    Node* lambda;
} LocalLambda;

// 関数型のローカル変数の、呼び出す以外の使い方。callee が NULL なら
// 値がどこかへ残りうる
typedef struct {
    int caller, offset;
    Function* callee;
    int q;
} LocalUse;

typedef struct {
    Class* klass;
    int offset;
    Targets targets;
    bool poisoned;
} FieldInfo;

typedef struct {
    int caller;
    Node* member;
    Node* value;
} FieldWrite;

#define GROW(array, count, cap) \
    do { \
        if ((count) == (cap)) { \
            (cap) = (cap) ? (cap) * 2 : 16; \
            (array) = realloc((array), (size_t)(cap) * sizeof(*(array))); \
        } \
    } while (0)

static FnInfo* infos;
static int ninfos, info_cap;
static CallSite* calls;
static int ncalls, call_cap;
static ParamFlow* flows;
static int nflows, flow_cap;
static LambdaArg* lambda_args;
static int nlambda_args, lambda_arg_cap;
static LocalLambda* local_lambdas;
static int nlocal_lambdas, local_lambda_cap;
static LocalUse* local_uses;
static int nlocal_uses, local_use_cap;
static FieldInfo* fields;
static int nfields, field_cap;
static FieldWrite* writes;
static int nwrites, write_cap;
static bool fields_unknown; // どのフィールドか分からない書き込みがある
static Function* prog_list;

static bool is_fn_type(Type* t) {
    return t && t->kind == TY_FUNC;
}

static bool is_template(Function* fn) {
    return fn->tparam_count > 0 || (fn->klass && fn->klass->tparam_count > 0);
}

static int info_of(Function* fn) {
    if (fn->llvm_closure_index) {
        return fn->llvm_closure_index - 1;
    }
    GROW(infos, ninfos, info_cap);
    FnInfo* info = &infos[ninfos];
    memset(info, 0, sizeof(*info));
    info->fn = fn;
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        if (is_fn_type(fn->param_types[i])) {
            info->fn_params |= 1ULL << i;
        }
    }
    // memo は引数を保持しうるので、値が残らないとはみなさない
    info->noescape = fn->memo ? 0 : info->fn_params;
    fn->llvm_closure_index = ++ninfos;
    return ninfos - 1;
}

// slot が関数型の引数なら、その番号。そうでなければ -1
static int fn_param_of(int f, int slot) {
    FnInfo* info = &infos[f];
    for (int i = 0; i < info->fn->nparams && i < MAX_PARAMS; i++) {
        if ((info->fn_params >> i & 1) && layout_param_offset(i) == slot) {
            return i;
        }
    }
    return -1;
}

static int field_of(Class* klass, int offset) {
    for (int i = 0; i < nfields; i++) {
        if (fields[i].klass == klass && fields[i].offset == offset) {
            return i;
        }
    }
    GROW(fields, nfields, field_cap);
    fields[nfields] = (FieldInfo){.klass = klass, .offset = offset};
    return nfields++;
}

static void add_callee(int f, Function* callee) {
    info_of(callee); // 参照された関数は走査の対象にする
    FnInfo* info = &infos[f];
    GROW(info->callees, info->ncallees, info->callee_cap);
    info->callees[info->ncallees++] = callee;
}

static void add_call(int f, Node* call, Function* callee) {
    add_callee(f, callee);
    GROW(calls, ncalls, call_cap);
    calls[ncalls++] = (CallSite){f, call, callee};
}

// 直接呼び出しの解決先。llvm_emit.c の呼び出しの出し方に合わせる
static Function* direct_callee(Node* n) {
    switch (n->kind) {
        case ND_FUNCALL:
            if (n->lit_id > 0 || n->debug_call) {
                return NULL;
            }
            if (n->klass) {
                return n->func; // 構築は __init__ を呼ぶ
            }
            if (n->builtin) {
                return NULL;
            }
            return n->func ? n->func : find_plain_function(prog_list, n->name, n->len);
        case ND_MCALL:
            return n->builtin ? NULL : n->func;
        case ND_MEMBER:
        case ND_MINMAX:
            return n->func;
        default:
            return NULL;
    }
}

// 呼び出しの args の先頭が、呼び出し先の何番目の引数か
static int first_arg_index(Node* call) {
    return call->kind == ND_MCALL || call->klass ? 1 : 0;
}

static void walk(int f, Node* n, Use use, Node* parent, int arg);

static void walk_list(int f, Node* n, Use use, Node* parent) {
    for (int i = 0; n; n = n->next, i++) {
        walk(f, n, use, parent, i);
    }
}

// 関数型の引数の値を使っている箇所
static void use_param(int f, int p, Use use, Node* parent, int arg) {
    uint64_t bit = 1ULL << p;
    if (use == USE_CALLEE) {
        return;
    }
    if (use == USE_ARG && parent->kind != ND_VCALL) {
        Function* callee = direct_callee(parent);
        int q = first_arg_index(parent) + arg;
        if (callee && q < MAX_PARAMS) {
            info_of(callee);
            GROW(flows, nflows, flow_cap);
            flows[nflows++] = (ParamFlow){f, p, callee, q};
            return;
        }
    }
    infos[f].noescape &= ~bit;
    if (use != USE_ARG && use != USE_RHS && use != USE_RETURN) {
        infos[f].unstable |= bit;
    }
}

static void add_local_use(int f, int offset, Function* callee, int q) {
    GROW(local_uses, nlocal_uses, local_use_cap);
    local_uses[nlocal_uses++] = (LocalUse){f, offset, callee, q};
}

// 引数でない関数型の変数を使っている箇所
static void use_local(int f, int offset, Use use, Node* parent, int arg) {
    if (use == USE_CALLEE || use == USE_LHS) {
        return;
    }
    if (use == USE_ARG && parent->kind != ND_VCALL) {
        Function* callee = direct_callee(parent);
        int q = first_arg_index(parent) + arg;
        if (callee && q < MAX_PARAMS) {
            info_of(callee);
            add_local_use(f, offset, callee, q);
            return;
        }
    }
    add_local_use(f, offset, NULL, 0);
}

static void walk(int f, Node* n, Use use, Node* parent, int arg) {
    if (n->kind == ND_LVAR) {
        int p = fn_param_of(f, n->offset);
        if (p >= 0) {
            use_param(f, p, use, parent, arg);
        } else if (!n->type || n->type->kind == TY_UNKNOWN || is_fn_type(n->type)) {
            use_local(f, n->offset, use, parent, arg);
        }
    }
    if (n->kind == ND_FUNCREF || n->kind == ND_LAMBDA) {
        if (n->func) {
            add_callee(f, n->func);
            infos[info_of(n->func)].address_taken = true;
        }
        // 別の環境に入った値は、いつまで残るか追わない
        for (Capture* c = n->captures; c; c = c->next) {
            int p = c->src_is_env ? -1 : fn_param_of(f, c->src_offset);
            if (p < 0 && !c->src_is_env && is_fn_type(c->type)) {
                add_local_use(f, c->src_offset, NULL, 0);
            }
            if (p >= 0) {
                infos[f].noescape &= ~(1ULL << p);
                if (c->by_ref) {
                    infos[f].unstable |= 1ULL << p;
                }
            }
        }
        return;
    }

    bool fn_field = n->kind == ND_MEMBER && !n->func && is_fn_type(n->type);
    if (fn_field && use == USE_OTHER) {
        // アドレスを取る、交換するなど。書き換わる先を追えないので諦める
        if (n->klass) {
            int k = field_of(n->klass, n->offset);
            fields[k].poisoned = true;
        } else {
            fields_unknown = true;
        }
    }

    Function* callee = direct_callee(n);
    if (callee) {
        add_call(f, n, callee);
    }
    if (n->kind == ND_VCALL) {
        FnInfo* info = &infos[f];
        GROW(info->vcalls, info->nvcalls, info->vcall_cap);
        info->vcalls[info->nvcalls++] = n;
        if (n->vcall_target) {
            add_call(f, n, n->vcall_target);
        }
    }
    if (n->kind == ND_ASSIGN && n->left_child->kind == ND_MEMBER && !n->left_child->func
            && (is_fn_type(n->left_child->type) || is_fn_type(n->right_child->type))) {
        if (n->left_child->klass) {
            GROW(writes, nwrites, write_cap);
            writes[nwrites++] = (FieldWrite){f, n->left_child, n->right_child};
        } else {
            fields_unknown = true;
        }
    }

    if (n->kind == ND_ASSIGN && n->left_child->kind == ND_LVAR && n->right_child->kind == ND_LAMBDA
            && n->right_child->captures && n->right_child->func
            && fn_param_of(f, n->left_child->offset) < 0) {
        GROW(local_lambdas, nlocal_lambdas, local_lambda_cap);
        local_lambdas[nlocal_lambdas++] = (LocalLambda){f, n->left_child->offset, n->right_child};
    }

    Use left = USE_OTHER, right = USE_OTHER, args = USE_OTHER;
    if (n->kind == ND_VCALL) {
        left = USE_CALLEE;
        args = USE_ARG;
    } else if (n->kind == ND_FUNCALL || n->kind == ND_MCALL) {
        args = USE_ARG;
    } else if (n->kind == ND_ASSIGN) {
        left = USE_LHS;
        right = USE_RHS;
    } else if (n->kind == ND_RETURN) {
        left = USE_RETURN;
    }

    if (args == USE_ARG && callee) {
        int i = first_arg_index(n);
        for (Node* a = n->args; a; a = a->next, i++) {
            if (a->kind == ND_LAMBDA && a->captures && a->func && i < MAX_PARAMS) {
                GROW(lambda_args, nlambda_args, lambda_arg_cap);
                lambda_args[nlambda_args++] = (LambdaArg){f, n, a, callee, i, use == USE_RETURN};
            }
        }
    }

    walk_list(f, n->left_child, left, n);
    walk_list(f, n->right_child, right, n);
    walk_list(f, n->args, args, n);
    walk_list(f, n->cond, USE_OTHER, n);
    walk_list(f, n->then, USE_OTHER, n);
    walk_list(f, n->els, USE_OTHER, n);
    walk_list(f, n->init, USE_OTHER, n);
    walk_list(f, n->inc, USE_OTHER, n);
    walk_list(f, n->body, USE_OTHER, n);
    walk_list(f, n->drop_frees, USE_OTHER, n);
    walk_list(f, n->reresolve, USE_OTHER, n);
}

// 出力されうる関数をすべて走査する。__init__ とラムダは、構築やラムダ式から
// 参照されるものだけを見る（使わない構築子のラムダを混ぜないため）
static void collect(Function* prog) {
    for (Function* fn = prog; fn; fn = fn->next) {
        bool init = fn->klass && fn->len == 8 && !memcmp(fn->name, "__init__", 8);
        if (!fn->is_lambda && !init && !is_template(fn) && fn_body_checked(fn)) {
            info_of(fn);
        }
    }
    for (int f = 0; f < ninfos; f++) {
        Function* fn = infos[f].fn;
        if (is_template(fn) || !fn_body_checked(fn)) {
            infos[f].noescape = 0;
            continue;
        }
        walk_list(f, fn->body, USE_OTHER, NULL);
    }
}

static void solve_escape(void) {
    bool changed = true;
    while (changed) {
        changed = false;
        for (int i = 0; i < nflows; i++) {
            ParamFlow* flow = &flows[i];
            uint64_t bit = 1ULL << flow->p;
            if ((infos[flow->caller].noescape & bit)
                    && !(infos[info_of(flow->callee)].noescape >> flow->q & 1)) {
                infos[flow->caller].noescape &= ~bit;
                changed = true;
            }
        }
    }
}

// 関数値の呼び出しの型。機械語の引数が食い違う関数は呼び先になれない
static int type_class(Type* t) {
    if (!t || t->kind == TY_UNKNOWN) {
        return -1;
    }
    switch (t->kind) {
        case TY_FLOAT: return 1;
        case TY_ARRAY: return 2;
        case TY_TUPLE: return 3;
        case TY_FUNC: return 4;
        case TY_CLASS: return type_is_owned_class(t) || is_str_type(t) ? 5 : -1;
        default: return 0;
    }
}

static bool may_differ(Type* a, Type* b) {
    int x = type_class(a), y = type_class(b);
    return x >= 0 && y >= 0 && x != y;
}

static bool may_call(Node* vcall, Function* fn) {
    Type* type = vcall->left_child->type;
    if (!is_fn_type(type)) {
        return true;
    }
    if (type->func_nparams != fn->nparams) {
        return false;
    }
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        if (fn->param_borrow[i] == BORROW_NONE && may_differ(type->func_params[i], fn->param_types[i])) {
            return false;
        }
    }
    return !may_differ(type->func_ret, fn->return_type);
}

// f から呼び出しをたどって f に戻れるか。戻れるなら、呼び出し先へフレーム内の
// 環境を渡すと末尾呼び出しが消せず、深い再帰がスタックを使い切りうる
static bool is_recursive(int f) {
    if (infos[f].recursive) {
        return infos[f].recursive == 2;
    }
    bool* seen = calloc((size_t)ninfos, sizeof(bool));
    int* queue = malloc((size_t)ninfos * sizeof(int));
    int head = 0, tail = 0;
    bool found = false;
    queue[tail++] = f;
    while (head < tail && !found) {
        FnInfo* info = &infos[queue[head++]];
        for (int i = 0; i < info->ncallees && !found; i++) {
            int g = info->callees[i]->llvm_closure_index - 1;
            found = g == f;
            if (!seen[g]) {
                seen[g] = true;
                if (g != f) {
                    queue[tail++] = g;
                }
            }
        }
        for (int i = 0; i < info->nvcalls && !found; i++) {
            for (int g = 0; g < ninfos && !found; g++) {
                if (!infos[g].address_taken || !may_call(info->vcalls[i], infos[g].fn)) {
                    continue;
                }
                found = g == f;
                if (!seen[g]) {
                    seen[g] = true;
                    if (g != f) {
                        queue[tail++] = g;
                    }
                }
            }
        }
    }
    free(seen);
    free(queue);
    infos[f].recursive = found ? 2 : 1;
    return found;
}

// インラインのタプルは環境の中に本体があるので、環境より長く
// 参照が残らないとは言い切れない
static bool holds_inline_tuple(Node* lambda) {
    for (Capture* c = lambda->captures; c; c = c->next) {
        if (!c->by_ref && c->type && c->type->kind == TY_TUPLE && type_inline_eligible(c->type)) {
            return true;
        }
    }
    return false;
}

// 呼び出し先が値を持ち続けないので、ラムダは呼び出しの間しか生きない
static bool dies_with_call(LambdaArg* arg) {
    return (infos[info_of(arg->callee)].noescape >> arg->q & 1)
        && !arg->lambda->func->local_def_self_offset;
}

// 変数に束縛したラムダが、関数の外へ残らないか
static bool dies_with_frame(LocalLambda* local) {
    if (local->lambda->func->local_def_self_offset) {
        return false;
    }
    for (int i = 0; i < nlocal_uses; i++) {
        LocalUse* use = &local_uses[i];
        if (use->caller == local->caller && use->offset == local->offset
                && !(use->callee && (infos[info_of(use->callee)].noescape >> use->q & 1))) {
            return false;
        }
    }
    return true;
}

static void borrow_all(Node* lambda, bool borrowed) {
    for (Capture* c = lambda->captures; c; c = c->next) {
        c->borrowed = borrowed && !c->by_ref;
    }
}

// lambda が生きる間（node を評価する間）に値が変わる捕捉は、借用をやめる。
// whole なら node は f の本体全体
static void keep_stable_borrows(int f, Node* node, Node* lambda, bool whole) {
    Function* fn = infos[f].fn;
    bool writes = effect_lambda_writes_captures(lambda->func);
    for (Capture* c = lambda->captures; c; c = c->next) {
        if (!c->borrowed) {
            continue;
        }
        bool stable;
        if (c->src_is_env) {
            Capture* parent = fn->captures;
            while (parent && parent->env_offset != c->src_offset) {
                parent = parent->next;
            }
            stable = parent && !parent->by_ref && !effect_lambda_writes_captures(fn);
        } else {
            stable = effect_value_stable(fn, node, c->src_offset, whole);
        }
        c->borrowed = !writes && stable;
    }
}

static void mark_scoped_lambdas(bool optimize) {
    for (int i = 0; i < nlambda_args; i++) {
        Node* lambda = lambda_args[i].lambda;
        lambda->closure_on_stack = true;
        lambda->closure_release = true;
        borrow_all(lambda, true);
    }
    // 同じラムダ式が複数の場所に現れるときは、すべてが条件を満たす必要がある
    for (int i = 0; i < nlambda_args; i++) {
        LambdaArg* arg = &lambda_args[i];
        Node* lambda = arg->lambda;
        if (!dies_with_call(arg)) {
            lambda->closure_on_stack = false;
            lambda->closure_release = false;
            borrow_all(lambda, false);
            continue;
        }
        keep_stable_borrows(arg->caller, arg->call, lambda, false);
        bool recursive = is_recursive(arg->caller);
        if (!optimize || recursive || holds_inline_tuple(lambda)) {
            lambda->closure_on_stack = false;
        }
        // 解放を足すと末尾呼び出しが消せず、深い再帰がスタックを使い切りうる
        if (recursive && arg->returned) {
            lambda->closure_release = false;
        }
    }
    for (int i = 0; i < nlocal_lambdas; i++) {
        LocalLambda* local = &local_lambdas[i];
        if (!dies_with_frame(local)) {
            continue;
        }
        borrow_all(local->lambda, true);
        keep_stable_borrows(local->caller, infos[local->caller].fn->body, local->lambda, true);
        local->lambda->closure_on_stack = optimize && !holds_inline_tuple(local->lambda)
            && !is_recursive(local->caller);
    }
}

bool closure_capture_escapes(Node* lambda, Capture* capture) {
    if (capture->by_ref || !type_is_owned_class(capture->type)) {
        return true;
    }
    // 値の複製と、呼び出し中だけの借用は捕捉元の寿命を延ばさない。
    // フレーム内で使われるラムダは捕捉元のブロックを出ても残りうる。
    return capture->borrowed && !lambda->closure_release;
}

static bool join(Targets* into, Targets from) {
    if (into->many || (!from.many && (!from.fn || from.fn == into->fn))) {
        return false;
    }
    if (from.many || into->fn) {
        into->many = true;
        into->fn = NULL;
    } else {
        into->fn = from.fn;
    }
    return true;
}

// 式の値になりうる関数。引数は呼び出し元をさかのぼる
static Targets targets_of(int f, Node* value, Targets (*params)[MAX_PARAMS]) {
    Targets unknown = {.many = true};
    if ((value->kind == ND_FUNCREF || value->kind == ND_LAMBDA) && value->func) {
        return (Targets){.fn = value->func};
    }
    if (value->kind == ND_LVAR) {
        int p = fn_param_of(f, value->offset);
        return p >= 0 && !(infos[f].unstable >> p & 1) ? params[f][p] : unknown;
    }
    if (value->kind == ND_MEMBER && !value->func && value->klass) {
        int k = field_of(value->klass, value->offset);
        FieldInfo* field = &fields[k];
        return field->poisoned ? unknown : field->targets;
    }
    return unknown;
}

static void solve_fields(void) {
    if (fields_unknown) {
        return;
    }
    Targets (*params)[MAX_PARAMS] = calloc((size_t)ninfos, sizeof(*params));
    // 呼び出し元を数え切れない関数の引数は不明
    for (int f = 0; f < ninfos; f++) {
        Function* fn = infos[f].fn;
        bool hidden_callers = infos[f].address_taken || fn->memo
            || (fn->klass && fn->len > 2 && !memcmp(fn->name, "__", 2)
                && !(fn->len == 8 && !memcmp(fn->name, "__init__", 8)));
        for (int p = 0; p < MAX_PARAMS; p++) {
            params[f][p].many = hidden_callers;
        }
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (int i = 0; i < ncalls; i++) {
            Node* call = calls[i].call;
            int g = calls[i].callee->llvm_closure_index - 1;
            // レシーバは呼び出し先の先頭の引数になる
            if ((call->kind == ND_MCALL || call->kind == ND_MEMBER) && (infos[g].fn_params & 1)) {
                changed |= join(&params[g][0], targets_of(calls[i].caller, call->left_child, params));
            }
            if (call->kind != ND_FUNCALL && call->kind != ND_MCALL && call->kind != ND_VCALL) {
                continue;
            }
            int p = call->kind == ND_VCALL ? 0 : first_arg_index(call);
            for (Node* a = call->args; a && p < MAX_PARAMS; a = a->next, p++) {
                if (infos[g].fn_params >> p & 1) {
                    changed |= join(&params[g][p], targets_of(calls[i].caller, a, params));
                }
            }
        }
        for (int i = 0; i < nwrites; i++) {
            Targets value = targets_of(writes[i].caller, writes[i].value, params);
            int k = field_of(writes[i].member->klass, writes[i].member->offset);
            changed |= join(&fields[k].targets, value);
        }
    }
    free(params);
}

static void mark_direct_fields(void) {
    if (fields_unknown) {
        return;
    }
    for (int f = 0; f < ninfos; f++) {
        for (int i = 0; i < infos[f].nvcalls; i++) {
            Node* vcall = infos[f].vcalls[i];
            Node* callee = vcall->left_child;
            if (vcall->vcall_target || callee->kind != ND_MEMBER || callee->func || !callee->klass) {
                continue;
            }
            int k = field_of(callee->klass, callee->offset);
            FieldInfo* field = &fields[k];
            if (!field->poisoned && !field->targets.many && field->targets.fn
                    && may_call(vcall, field->targets.fn)) {
                vcall->devirt_target = field->targets.fn;
            }
        }
    }
}

void closures_analyze(Function* prog, bool optimize) {
    prog_list = prog;
    collect(prog);
    solve_escape();
    mark_scoped_lambdas(optimize);
    if (!optimize) {
        return;
    }
    for (int f = 0; f < ninfos; f++) {
        infos[f].fn->llvm_stable_fn_params = infos[f].fn_params & ~infos[f].unstable;
    }
    solve_fields();
    mark_direct_fields();
}
