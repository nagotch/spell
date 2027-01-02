#include "spell.h"
#include <string.h>

static void name_call(Node* node, char* name) {
    node->kind = ND_FUNCALL;
    node->name = name;
    node->len = (int)strlen(name);
}

static Node* call_node(char* name, Node* args, Token* tok) {
    Node* node = create_node(ND_FUNCALL);
    name_call(node, name);
    node->args = args;
    node->tok = tok;
    return node;
}

Node* desugar_string(Node* node) {
    Token* literal = node->literal_tok;
    Node* chars = create_node(ND_ARRAY);
    chars->tok = node->val ? literal : node->tok;
    chars->offset = node->offset;
    chars->array_len = literal->len;
    chars->lit_id = node->lit_id;
    Node** tail = &chars->body;
    for (int i = 0; i < literal->len; i++) {
        *tail = create_number_node(literal->str[i]);
        tail = &(*tail)->next;
    }
    name_call(node, "str");
    node->args = chars;
    node->val = 0;
    node->offset = 0;
    node->literal_tok = NULL;
    return node;
}

static Node* local_ref(int offset, Token* tok) {
    Node* node = create_node(ND_LVAR);
    node->offset = offset;
    node->tok = tok;
    return node;
}

static Node* assignment(Node* target, Node* value, Token* tok) {
    Node* node = create_node(ND_ASSIGN);
    node->left_child = target;
    node->right_child = value;
    node->tok = tok;
    return node;
}

static Node* decrement(Node* target, int offset, Token* tok) {
    Node* one = create_number_node(1);
    one->tok = tok;
    Node* node = assignment(target, one, tok);
    node->kind = ND_OPASSIGN;
    node->offset = offset;
    node->op.binop = OP_SUB;
    return node;
}

static Node* block_node(Node* body, Token* tok) {
    Node* node = create_node(ND_BLOCK);
    node->body = body;
    node->tok = tok;
    return node;
}

// 入力文の mode は 0 が `>>`（期待型に従う）、1 が `>>>`（str）
static Node* input_node(int mode, Token* tok) {
    Node* node = create_node(ND_INPUT);
    node->tok = tok;
    if (mode == 1) {
        node->ctor_targs[0] = find_class("str", 3)->type;
        node->ctor_targ_count = 1;
    }
    return node;
}

static Node* indexed_target(Node* base, InputDim* dims, int depth, bool minus) {
    Node* target = create_node(base->kind);
    *target = *base;
    for (int i = 0; i < depth; i++) {
        Node* idx = create_node(ND_INDEX);
        idx->tok = base->tok;
        idx->left_child = target;
        idx->right_child = local_ref(minus ? dims[i].dec_index_offset : dims[i].index_offset, base->tok);
        target = idx;
    }
    return target;
}

static Node* count_loop(Node* count, int iter, int index, Node* body, Token* tok, Token* local_tok) {
    Node* loop = create_node(ND_FOR);
    loop->tok = tok;
    loop->init = call_node("__count_range", count, local_tok);
    loop->offset = iter;
    loop->left_child = local_ref(index, local_tok);
    loop->then = block_node(body, local_tok);
    return loop;
}

static Node* input_repeat(InputDim* dim, Token* tok) {
    Node* node = create_node(ND_BINOP);
    node->op.binop = OP_MUL;
    node->tok = tok;
    node->left_child = dim->placeholder;
    node->right_child = local_ref(dim->count_offset, tok);
    return node;
}

// 個数式を左から一度だけ評価し、小配列を各枠で新しく作ってから読む。
// 入力修飾子の減算は全要素を読み終えた後に行う。
static Node** expand_count_input(Node* item, Node** tail) {
    InputDim* dims = item->input_dims;
    int depth = item->array_len;
    Token* name = item->left_child->tok;
    Node* count = item->args;
    for (int i = 0; i < depth; i++) {
        Node* next = count->next;
        // 元の個数式の連鎖は参照しない。各代入は対応する式だけを評価する。
        count->next = NULL;
        *tail = assignment(local_ref(dims[i].count_offset, name), count, name);
        tail = &(*tail)->next;
        count = next;
    }
    *tail = assignment(item->left_child, input_repeat(&dims[0], name), name);
    (*tail)->input_fill = depth == 1;
    tail = &(*tail)->next;
    Node* inner = assignment(indexed_target(item->right_child, dims, depth, false),
                             input_node(item->val, item->tok), name);
    inner->input_fill = depth == 1;
    for (int i = depth - 1; i >= 0; i--) {
        if (i < depth - 1) {
            Node* row = assignment(indexed_target(item->right_child, dims, i + 1, false),
                                   input_repeat(&dims[i + 1], name), name);
            row->next = inner;
            inner = row;
        }
        inner = count_loop(local_ref(dims[i].count_offset, name), dims[i].iter_offset,
                           dims[i].index_offset, inner, item->tok, name);
    }
    if (depth == 2) {
        inner->input_rect_target = item->left_child;
        inner->input_rect_cols = dims[1].count_offset;
    }
    *tail = inner;
    tail = &inner->next;
    if (item->input_minus) {
        inner = decrement(indexed_target(item->right_child, dims, depth, true), item->offset, name);
        inner->input_fill = depth == 1;
        for (int i = depth - 1; i >= 0; i--) {
            inner = count_loop(local_ref(dims[i].count_offset, name), dims[i].dec_iter_offset,
                               dims[i].dec_index_offset, inner, item->tok, name);
        }
        *tail = inner;
        tail = &inner->next;
    }
    free(dims);
    return tail;
}

static void expand_input_stmt(Node* node) {
    Node* body = NULL;
    Node** tail = &body;
    for (Node* item = node->body; item; item = item->next) {
        if (item->kind == ND_INPUT_COUNT) {
            tail = expand_count_input(item, tail);
            continue;
        }
        Token* name = item->left_child->tok;
        Node* read = assignment(item->left_child, input_node(item->val, node->tok), name);
        read->input_minus = item->input_minus;
        if (item->input_minus) {
            // `a-` は整数の対象だけ
            read->right_child->ctor_targs[0] = &ty_int;
            read->right_child->ctor_targ_count = 1;
        }
        *tail = read;
        tail = &read->next;
        if (item->input_minus) {
            *tail = decrement(item->right_child, item->offset, name);
            tail = &(*tail)->next;
        }
    }
    *tail = node->then;
    node->then = NULL;
    if (body->next) {
        node->kind = ND_BLOCK;
        node->body = body;
    } else {
        body->next = node->next;
        *node = *body;
    }
}

static void expand_print(Node* node) {
    name_call(node, "print");
    if (!node->body) {
        return;
    }
    // オプションなしの複数値は、補間と同じ規則で文字列化する。
    Node* space = node->body;
    node->body = NULL;
    for (Node* value = node->args; space;) {
        Node* next_space = space->next;
        space->next = value->next;
        value->next = space;
        value = space->next;
        space = next_space;
    }
    Node* parts = create_node(ND_FSTR);
    parts->tok = node->tok;
    parts->args = node->args;
    node->args = parts;
}

// 中間値を2枠に交互に退避する。型検査は各比較の演算子を解決し、
// 検査済みの比較を短絡論理積でつなぐ。
static void expand_chain(Node* node) {
    Node* previous = node->left_child;
    node->left_child = NULL;
    int i = 0;
    for (Node* pair = node->body; pair; pair = pair->next, i++) {
        int offset = layout_frame_offset_after(node->offset, i % 2);
        Node* store = assignment(local_ref(offset, NULL), pair->left_child, NULL);
        pair->left_child = pair->val ? store : previous;
        pair->right_child = pair->val ? previous : store;
        previous = local_ref(offset, NULL);
    }
}

static void expand_syntax(Node* node) {
    switch (node->kind) {
    case ND_STRLIT:
        desugar_string(node);
        break;
    case ND_EXIT_SUGAR:
        name_call(node, "exit");
        break;
    case ND_YN_SUGAR:
        name_call(node, "print_yn");
        break;
    case ND_PRINT_SUGAR:
        expand_print(node);
        break;
    case ND_POSLIT:
        name_call(node, node->val == 2 ? "Pos2" : "Pos3");
        node->val = 0;
        break;
    case ND_RANGE_SUGAR:
        name_call(node, "Range");
        node->range_sugar = true;
        node->args = node->left_child;
        node->args->next = node->right_child;
        node->right_child->next = create_number_node(node->val);
        node->left_child = node->right_child = NULL;
        node->val = 0;
        break;
    case ND_CHAIN:
        if (node->left_child) {
            expand_chain(node);
        }
        break;
    case ND_SIGN_SUGAR:
        node->kind = ND_BINOP;
        node->left_child = create_number_node(0);
        break;
    case ND_FOR:
        if (node->unpack_stmt && node->unpack_stmt->kind == ND_LOOP_UNPACK) {
            node->unpack_stmt->next = node->then;
            node->then = block_node(node->unpack_stmt, node->tok);
        }
        break;
    case ND_LOOP_UNPACK:
        node->kind = ND_MULTIASSIGN;
        node->loop_unpack = true;
        node->args = local_ref(node->val, node->tok);
        node->array_len = 1;
        node->val = 0;
        break;
    case ND_FOREVER:
        node->kind = ND_WHILE;
        node->cond = create_number_node(1);
        node->cond->tok = node->tok;
        break;
    case ND_COUNT_FOR:
        node->kind = ND_FOR;
        node->init = call_node("__count_range", node->init, NULL);
        break;
    case ND_INPUT_STMT:
        expand_input_stmt(node);
        break;
    case ND_MULTI_INPUT: {
        // 対象ごとの代入にする。読み取りは対象の型に従う
        Node* input = node->args;
        Node* targets = node->body;
        Node** tail = &node->body;
        for (Node* target = targets; target;) {
            Node* next = target->next;
            target->next = NULL;
            Node* value = create_node(ND_INPUT);
            *value = *input;
            value->next = NULL;
            *tail = assignment(target, value, target->tok ? target->tok : node->tok);
            tail = &(*tail)->next;
            target = next;
        }
        node->args = NULL;
        node->kind = ND_BLOCK;
        break;
    }
    case ND_READ_DEC:
        name_call(node, "read_ints_dec");
        break;
    case ND_TESTCASE_DRIVER: {
        Token* tok = node->tok;
        int count = node->offset;
        // 1 ケースの本体を呼んだ後、そのケースで作ったグローバルを
        // 解放してゼロへ戻す（`<-` による途中終了も関数の return なので
        // ここを通る）
        Node* body = call_node("__spell_testcase", NULL, tok);
        Node* reset = create_node(ND_CASE_RESET);
        reset->tok = tok;
        body->next = reset;
        Node* loop = count_loop(local_ref(count, tok), node->idx_offset, node->place_offset,
                                body, tok, tok);
        loop->next = node->next;
        Node* read = assignment(local_ref(count, tok), input_node(0, tok), tok);
        read->next = loop;
        *node = *read;
        break;
    }
    default:
        break;
    }
}

// 文の並びにある複合代入は値が捨てられる（入れ子の文は親が印を付ける）
static void mark_discarded(Node* n) {
    for (; n; n = n->next) {
        n->value_discarded = true;
    }
}

static void desugar_node(Node* node) {
    if (!node) {
        return;
    }
    expand_syntax(node);
    desugar_node(node->left_child);
    desugar_node(node->right_child);
    desugar_node(node->cond);
    desugar_node(node->then);
    desugar_node(node->els);
    if (node->kind == ND_BLOCK && !node->comp_block) {
        mark_discarded(node->body);
    } else if (node->kind == ND_IF || node->kind == ND_WHILE) {
        mark_discarded(node->init);
        mark_discarded(node->then);
        mark_discarded(node->els);
        mark_discarded(node->inc);
    }

    desugar_node(node->init);
    desugar_node(node->inc);
    desugar_node(node->body);
    desugar_node(node->next);
    desugar_node(node->args);
    desugar_node(node->named_args);
    if (node->kind == ND_COMPREHENSION) {
        desugar_node(node->unpack_stmt);
    }

    if (node->kind == ND_OPASSIGN) {
        reject_tparam_target(node->left_child);
        Node* combined = create_node(ND_BINOP);
        combined->op = node->op;
        combined->tok = node->tok;
        combined->left_child = node->left_child;
        // ++ / -- は右辺を持たない複合代入として渡される。
        combined->right_child = node->right_child ? node->right_child : create_number_node(1);
        node->kind = ND_ASSIGN;
        node->right_child = combined;
        // 対象は読み取りでもあるため、定義収集では定義として数えない。
        node->from_opassign = true;
        node->opassign_value = !node->value_discarded;
    }
}

void desugar(Function* prog) {
    for (Function* fn = prog; fn; fn = fn->next) {
        mark_discarded(fn->body);
        desugar_node(fn->body);
        desugar_node(fn->guard);
        if (fn->klass) {
            for (Field* f = fn->klass->fields; f; f = f->next) {
                desugar_node(f->guard);
            }
        }
    }
}
