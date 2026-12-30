#include "spell.h"

// next は反復で扱い、構文の深さだけ再帰する
static void walk(Node* list, AstVisitor visit, void* ctx, PtrMap* seen) {
    for (Node* node = list; node; node = node->next) {
        if (seen) {
            if (ptr_map_get(seen, node)) {
                continue;
            }
            ptr_map_put(seen, node, node);
        }
        visit(node, ctx);
        walk(node->left_child, visit, ctx, seen);
        walk(node->right_child, visit, ctx, seen);
        walk(node->cond, visit, ctx, seen);
        walk(node->then, visit, ctx, seen);
        walk(node->els, visit, ctx, seen);
        walk(node->init, visit, ctx, seen);
        walk(node->inc, visit, ctx, seen);
        walk(node->args, visit, ctx, seen);
        walk(node->body, visit, ctx, seen);
    }
}

void ast_walk(Node* root, AstVisitor visit, void* ctx) {
    walk(root, visit, ctx, NULL);
}

void ast_walk_once(Node* root, AstVisitor visit, void* ctx) {
    PtrMap seen = {0};
    walk(root, visit, ctx, &seen);
    ptr_map_free(&seen);
}
