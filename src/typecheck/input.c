#include "spell.h"
#include "typecheck_internal.h"

// 型に従う入力: `in` を、読む型に応じた普通の式（読み取り関数の呼び出し、
// タプル、構築、__read__ の呼び出し）へ書き換えてから型検査する。

// 型をたどる深さの上限（自分自身を含む型を止める）
#define INPUT_DEPTH_MAX 32

void reject_default_int_input(Node* node) {
    if (node && node->input_default_int) {
        error_node(node, "float と混ぜる`in`は整数として読まれます。`in<float>`か`in<int>`と書いてください");
    }
}

static bool is_named_class(Type* t, const char* name) {
    return t->kind == TY_CLASS && (int)strlen(name) == t->klass->len
        && !memcmp(t->klass->name, name, t->klass->len);
}

static Node* input_new(NodeKind kind, Token* tok) {
    Node* node = create_node(kind);
    node->tok = tok;
    return node;
}

static Node* input_call(const char* name, Node* args, Token* tok) {
    Node* node = input_new(ND_FUNCALL, tok);
    node->name = (char*)name;
    node->len = (int)strlen(name);
    node->args = args;
    return node;
}

static Node* typed_input(Type* type, Token* tok) {
    Node* node = input_new(ND_INPUT, tok);
    node->ctor_targs[0] = type;
    node->ctor_targ_count = 1;
    return node;
}

// node を with の内容に置き換える（文の連なりは保つ）
static void replace_node(Node* node, Node* with) {
    Node* next = node->next;
    *node = *with;
    node->next = next;
}

// 期待型から、読む型を決める。dims は個数式の数。決められなければ NULL
static Type* type_from_expected(Node* node, Type* expected, int dims) {
    Type* t = expected;
    for (int i = 0; t && i < dims; i++) {
        t = t->kind == TY_ARRAY ? t->elem : NULL;
    }
    if (!t || t->kind == TY_UNKNOWN || t->kind == TY_VOID || t->kind == TY_VAR
            || t->kind == TY_FUNC || t->kind == TY_CHAR) {
        return NULL;
    }
    if (t->kind == TY_ARRAY) {
        if (dims == 0) {
            error_node(node, "配列を読むには要素数が必要です（`in[n]` / `in[h][w]`）");
        } else {
            error_node(node, "`%s`を要素に持つ配列は、行の長さが分からないので読めません（`in[h][w]`と書いてください）", type_text(t));
        }
        return NULL;
    }
    return t;
}

static void unreadable(Node* at, Type* t, const char* why) {
    error_node(at, "`%s`型は`in`で読めません（%s）", type_text(t), why);
}

// klass->fields は宣言の逆順なので、宣言順の配列にする
static Field** declared_fields(Class* klass, int* count) {
    int n = 0;
    for (Field* f = klass->fields; f; f = f->next) {
        n++;
    }
    Field** fields = calloc(n ? n : 1, sizeof(Field*));
    *count = n;
    for (Field* f = klass->fields; f; f = f->next) {
        fields[--n] = f;
    }
    return fields;
}

// klass に __init__ があるか。あれば、フィールドを宣言順に受け取るものが
// あるかを matched に入れる
static bool find_field_init(Class* klass, Field** fields, int nfields, bool* matched) {
    bool has_init = false;
    *matched = false;
    for (Function* fn = functions; fn && !*matched; fn = fn->next) {
        if (fn->klass != klass || fn->len != 8 || memcmp(fn->name, "__init__", 8)) {
            continue;
        }
        has_init = true;
        int i = 0;
        while (i < nfields && i + 1 < fn->nparams && fn->param_types[i + 1]
                && type_equals(fn->param_types[i + 1], fields[i]->type)) {
            i++;
        }
        *matched = i == nfields && fn->nparams == nfields + 1;
    }
    return has_init;
}

// 型 t の値を読めるかを、書き換える前に利用者の書いた `in` の位置で
// 確かめる（配列は prelude の関数が読むため、後からでは位置がずれる）
static bool check_readable(Node* at, Type* t, int depth) {
    if (t->kind == TY_INT || t->kind == TY_INF || t->kind == TY_FLOAT
            || is_named_class(t, "str")) {
        return true;
    }
    if (depth > INPUT_DEPTH_MAX) {
        unreadable(at, t, "自分自身を含む型です。`__read__`を定義してください");
        return false;
    }
    if (t->kind == TY_TUPLE) {
        for (int i = 0; i < t->count; i++) {
            if (!check_readable(at, t->elems[i], depth + 1)) {
                return false;
            }
        }
        return true;
    }
    if (t->kind == TY_ARRAY) {
        unreadable(at, t, "配列は要素数が必要です。`__read__`で読み方を定義してください");
        return false;
    }
    if (t->kind != TY_CLASS) {
        unreadable(at, t, "読める型は int、inf、float、str、タプル、value class、`__read__`を持つクラスです");
        return false;
    }
    Class* klass = class_of(t);
    Function* read = find_callable(klass, "__read__", 8);
    if (read && !read->is_auto_method) {
        if (read->nparams != 0) {
            unreadable(at, t, "`__read__`は引数を取らない形で定義してください");
            return false;
        }
        if (!read->return_type || !type_equals(t, read->return_type)) {
            unreadable(at, t, "`__read__`の戻り値の型には、そのクラスを書いてください");
            return false;
        }
        return true;
    }
    if (!klass->is_value) {
        unreadable(at, t, "`value class`にするか、`__read__`を定義してください");
        return false;
    }
    int nfields;
    Field** fields = declared_fields(klass, &nfields);
    bool matched;
    // __init__ の約束（正規化など）を飛ばして直接は書かない
    if (find_field_init(klass, fields, nfields, &matched) && !matched) {
        unreadable(at, t, "`__init__`の引数がフィールドの宣言順と合いません。`__read__`を定義してください");
        return false;
    }
    for (int i = 0; i < nfields; i++) {
        if (read && read->is_auto_method && type_equals(fields[i]->type, bool_type())) {
            continue;
        }
        if (!check_readable(at, fields[i]->type, depth + 1)) {
            return false;
        }
    }
    return true;
}

// クラスの値を、__read__ かフィールドの宣言順で読む式にする
static Type* input_object(Node* node, Type* type) {
    Class* klass = class_of(type);
    Token* tok = node->tok;
    Function* read = find_callable(klass, "__read__", 8);
    if (read) {
        Node* call = input_call("__read__", NULL, tok);
        call->input_klass = klass;
        call->func = read;
        replace_node(node, call);
        check_node(node);
        return type;
    }
    int nfields;
    Field** fields = declared_fields(klass, &nfields);
    bool matched;
    bool has_init = find_field_init(klass, fields, nfields, &matched);
    Node* args = NULL;
    Node** tail = &args;
    for (int i = 0; has_init && i < nfields; i++) {
        *tail = typed_input(fields[i]->type, tok);
        tail = &(*tail)->next;
    }
    Node* make = input_call("__init__", args, tok);
    make->name = klass->name;
    make->len = klass->len;
    make->input_klass = klass;
    if (has_init) {
        replace_node(node, make);
        return check_node(node);
    }
    // __init__ が無ければ、空の値を作ってフィールドへ順に読む
    int slot = tc_temp_slot();
    Node* block = input_new(ND_BLOCK, tok);
    block->body = tc_slot_assign(slot, make, klass->type, tok);
    Node** stmt = &block->body->next;
    for (int i = 0; i < nfields; i++) {
        Node* member = input_new(ND_MEMBER, tok);
        member->left_child = tc_slot_node(slot, klass->type, tok);
        member->name = fields[i]->name;
        member->len = fields[i]->len;
        member->input_field = true;
        Node* assign = input_new(ND_ASSIGN, tok);
        assign->left_child = member;
        assign->right_child = typed_input(fields[i]->type, tok);
        *stmt = assign;
        stmt = &assign->next;
    }
    *stmt = tc_slot_node(slot, klass->type, tok);
    block->type = klass->type;
    replace_node(node, block);
    check_node(node);
    return klass->type;
}

// 値1つを読む式にする
static Type* input_scalar(Node* node, Type* type) {
    Token* tok = node->tok;
    bool defaulted = node->input_default_int;
    if (type->kind == TY_INT) {
        Node* call = input_call("read_int", NULL, tok);
        call->input_default_int = defaulted;
        replace_node(node, call);
    } else if (type->kind == TY_INF) {
        Node* widen = input_new(ND_WIDEN, tok);
        widen->left_child = input_call("read_int", NULL, tok);
        widen->type = &ty_inf;
        replace_node(node, widen);
    } else if (type->kind == TY_FLOAT) {
        replace_node(node, input_call("__read_float", NULL, tok));
    } else if (is_named_class(type, "str")) {
        replace_node(node, input_call("read_token", NULL, tok));
    } else if (type->kind == TY_TUPLE) {
        Node* tuple = input_new(ND_TUPLE, tok);
        Node** tail = &tuple->args;
        for (int i = 0; i < type->count; i++) {
            *tail = typed_input(type->elems[i], tok);
            tail = &(*tail)->next;
        }
        replace_node(node, tuple);
    } else {
        return input_object(node, type);
    }
    return check_node(node);
}

Type* check_input(Node* node, Type* expected) {
    if (node->val == 2) {
        replace_node(node, input_call("read_line", NULL, node->tok));
        return check_node(node);
    }
    int dims = 0;
    for (Node* arg = node->args; arg; arg = arg->next) {
        dims++;
    }
    Type* type = node->ctor_targ_count ? node->ctor_targs[0]
        : type_from_expected(node, expected, dims);
    if (!type) {
        type = &ty_int;
        node->input_default_int = true;
    }
    // 読み取り関数へ書き換えた後に型指定が残ると、構築の型引数と解釈される
    node->ctor_targ_count = 0;
    if (!check_readable(node, type, 0)) {
        return &ty_unknown;
    }
    if (dims == 0) {
        return input_scalar(node, type);
    }
    const char* name = dims == 1 ? "__read_array" : "__read_array2";
    if (type->kind == TY_INT) {
        name = dims == 1 ? "read_ints" : "read_ints2";
    } else if (dims == 1 && is_named_class(type, "str")) {
        name = "read_tokens";
    }
    Node* call = input_call(name, node->args, node->tok);
    if (name[0] == '_') {
        call->ctor_targs[0] = type;
        call->ctor_targ_count = 1;
    }
    replace_node(node, call);
    return check_node(node);
}
