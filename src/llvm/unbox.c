#include <stdlib.h>
#include <string.h>

#include "llvm/unbox.h"

static Function* prog_list;
static Function** queue;
static int queue_count, queue_cap;

static Class* origin_of(Class* klass) {
    return klass->origin ? klass->origin : klass;
}

static bool is_init(const Function* fn) {
    return fn->klass && fn->len == 8 && !memcmp(fn->name, "__init__", 8);
}

static bool is_template(const Function* fn) {
    return fn->tparam_count > 0 || (fn->klass && fn->klass->tparam_count > 0);
}

static Class* class_of_type(Type* type) {
    return type && type->kind == TY_CLASS && type->klass ? layout_class(type) : NULL;
}

int unbox_class_words(Class* klass) {
    if (!klass || klass->tparam_count > 0) {
        return 0;
    }
    Class* origin = origin_of(klass);
    if (!origin->is_value || origin->is_enum || origin->llvm_mutated
            || class_has_lang(origin, "bool")) {
        return 0;
    }
    // フィールドの並びはオフセット順とは限らない
    int words = 0;
    for (Field* field = klass->fields; field; field = field->next) {
        if (++words > 2 || !type_is_inline_scalar(field->type)) {
            return 0;
        }
    }
    for (Field* field = klass->fields; field; field = field->next) {
        if (field->offset != 0 && (words != 2 || field->offset != layout_word_bytes())) {
            return 0;
        }
    }
    return words;
}

int unbox_words(Type* type) {
    return unbox_class_words(class_of_type(type));
}

bool unbox_is_init(const Function* fn) {
    return is_init(fn) && unbox_class_words(fn->klass) != 0;
}

bool unbox_visited(const Function* fn) {
    return fn->llvm_unbox_seen;
}

// ---- 書き換えの検出 ----

static void enqueue(Function* fn) {
    if (!fn || fn->llvm_unbox_seen || is_template(fn)) {
        return;
    }
    fn->llvm_unbox_seen = true;
    if (queue_count == queue_cap) {
        queue_cap = queue_cap ? queue_cap * 2 : 64;
        queue = realloc(queue, (size_t)queue_cap * sizeof(*queue));
    }
    queue[queue_count++] = fn;
}

static void mark_mutated(Class* klass) {
    if (klass) {
        origin_of(klass)->llvm_mutated = true;
    }
}

// 持ち主の型が分からないフィールドへの書き込みは、同じ名前を持つ
// 全ての value class の書き換えとみなす
static void mark_by_field_name(const char* name, int len) {
    for (Class* k = spell_all_classes(); k; k = k->next) {
        if (!k->is_value) {
            continue;
        }
        for (Field* f = k->fields; f; f = f->next) {
            if (f->len == len && !memcmp(f->name, name, (size_t)len)) {
                mark_mutated(k);
                break;
            }
        }
    }
}

static bool is_self(const Node* n) {
    return n && n->kind == ND_LVAR && n->offset == layout_param_offset(0);
}

// place への書き込み（またはアドレスの取得）。経路にあるフィールドの
// 持ち主は、実体がその場で書き換わりうる。
static void note_write(Node* place) {
    while (place) {
        switch (place->kind) {
            case ND_MEMBER: {
                if (place->func) {
                    return;
                }
                Class* owner = place->left_child ? class_of_type(place->left_child->type) : NULL;
                if (!owner) {
                    owner = place->klass;
                }
                if (owner) {
                    mark_mutated(owner);
                } else {
                    mark_by_field_name(place->name, place->len);
                }
                place = place->left_child;
                break;
            }
            case ND_INDEX:
            case ND_TINDEX:
            case ND_UNARY:
            case ND_BINOP:
            case ND_RANGESUM:
                place = place->left_child;
                break;
            case ND_ASSIGN:
                // 複合代入の下ろし形は、途中の入れ物を一時スロットへ退避しながら辿る
                place = place->right_child;
                break;
            case ND_BLOCK:
                place = place->body;
                while (place && place->next) {
                    place = place->next;
                }
                break;
            default:
                return;
        }
    }
}

static void walk(Function* fn, Node* n, bool field_owner) {
    bool init = is_init(fn);
    for (; n; n = n->next, field_owner = false) {
        // 構築中は自分のフィールドの直接読み書きだけを許す。
        // self 自体が式に現れる場合、初期化途中の実体が別の場所に渡りうる。
        if (init && !field_owner && is_self(n)) {
            mark_mutated(fn->klass);
        }
        switch (n->kind) {
            case ND_ASSIGN: {
                Node* dest = n->left_child;
                if (!(init && dest && dest->kind == ND_MEMBER && !dest->func && is_self(dest->left_child))) {
                    note_write(dest);
                }
                break;
            }
            case ND_OPASSIGN:
            case ND_APPEND:
                note_write(n->left_child);
                break;
            case ND_EXCHANGE:
            case ND_EXCHANGE_SLOTS:
                note_write(n->left_child);
                note_write(n->right_child);
                break;
            case ND_UNARY:
                if (n->op.unop == OP_ADDR) {
                    note_write(n->left_child);
                }
                break;
            default:
                break;
        }
        note_write(n->reresolve);
        note_write(n->extreme_store);
        // 構築以外で __init__ を呼ぶと、既にある実体を書き換える
        if (n->func && is_init(n->func) && !(n->kind == ND_FUNCALL && n->klass)) {
            mark_mutated(n->func->klass);
        }
        // 捕捉から構築中の self に触れられる場合も箱のままにする
        if (init) {
            for (Capture* c = n->captures; c; c = c->next) {
                if (!c->src_is_env && c->src_offset == layout_param_offset(0)) {
                    mark_mutated(fn->klass);
                }
            }
        }

        enqueue(n->func);
        enqueue(n->vcall_target);
        enqueue(n->devirt_target);
        if (n->kind == ND_FUNCALL && !n->func && !n->klass && !n->builtin && !n->lit_id
                && !n->debug_call) {
            enqueue(find_plain_function(prog_list, n->name, n->len));
        }

        walk(fn, n->left_child, n->kind == ND_MEMBER && !n->func);
        Node* children[] = {
            n->right_child, n->cond, n->then, n->els, n->init, n->inc, n->args,
            n->named_args, n->body, n->drop_frees, n->reresolve, n->extreme_store,
        };
        for (size_t i = 0; i < sizeof(children) / sizeof(children[0]); i++) {
            walk(fn, children[i], false);
        }
    }
}

void unbox_analyze(Function* prog, Function* main_fn, Function* prelude_init, Function* user_init) {
    prog_list = prog;
    enqueue(main_fn);
    enqueue(prelude_init);
    enqueue(user_init);
    for (int i = 0; i < queue_count; i++) {
        walk(queue[i], queue[i]->body, false);
    }
    free(queue);
    queue = NULL;
    queue_count = queue_cap = 0;
}
