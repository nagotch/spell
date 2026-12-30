// 名前表（locals / globals）の索引。
//
// 名前表は先頭へ足すだけの連結リストで、ブロックを抜けるときは先頭を
// 控えた位置へ巻き戻す。根（最も古い束縛）を共有するリストごとに、
// いま索引に載っている経路を stack に持ち、検索のたびに目的の先頭まで
// 差分だけを載せ替える。束縛の追加と巻き戻しは通常1回ずつなので、
// 検索は束縛の数によらず定数時間になる
#include "spell.h"
#include "parse_internal.h"

struct SymChain {
    LVar** stack; // 深さ d の束縛
    int len;
    int cap;
    StrMap names; // 名前 -> 載っている中で最も新しい束縛
};

static bool indexed(const LVar* v) {
    return v->chain && v->depth < v->chain->len && v->chain->stack[v->depth] == v;
}

static void pop(SymChain* c) {
    LVar* v = c->stack[--c->len];
    if (v->name) {
        str_map_put(&c->names, v->name, v->len, v->shadowed);
    }
}

static void push(SymChain* c, LVar* v) {
    if (c->len == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 16;
        c->stack = realloc(c->stack, c->cap * sizeof(LVar*));
    }
    v->chain = c;
    v->depth = c->len;
    c->stack[c->len++] = v;
    if (v->name) {
        v->shadowed = str_map_get(&c->names, v->name, v->len);
        str_map_put(&c->names, v->name, v->len, v);
    }
}

// head を先頭とする経路を索引に載せる
static SymChain* sync_chain(LVar* head) {
    if (indexed(head) && head->depth == head->chain->len - 1) {
        return head->chain;
    }
    static LVar** pending;
    static int cap;
    int n = 0;
    LVar* p = head;
    for (; p && !indexed(p); p = p->next) {
        if (n == cap) {
            cap = cap ? cap * 2 : 16;
            pending = realloc(pending, cap * sizeof(LVar*));
        }
        pending[n++] = p;
    }
    SymChain* c;
    if (p) {
        c = p->chain;
    } else {
        LVar* root = pending[n - 1];
        c = root->chain ? root->chain : calloc(1, sizeof(SymChain));
    }
    while (c->len > (p ? p->depth + 1 : 0)) {
        pop(c);
    }
    while (n > 0) {
        push(c, pending[--n]);
    }
    return c;
}

LVar* sym_find(LVar* head, const char* name, int len) {
    if (!head) {
        return NULL;
    }
    LVar* v = str_map_get(&sync_chain(head)->names, name, len);
    while (v && v->hidden) {
        v = v->shadowed;
    }
    return v;
}

void sym_reset(LVar* head) {
    // 新しい束縛がまだ検索されていなくても、以前の経路を無効にする
    while (head && !head->chain) {
        head = head->next;
    }
    if (head) {
        head->chain->len = 0;
        str_map_free(&head->chain->names);
    }
}
