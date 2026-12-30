#include "spell.h"

// key の枠。無ければ入るべき空き枠（key == NULL）
static StrPair* slot(const StrMap* sm, const char* key, int len) {
    uint64_t hash = 1469598103934665603u;
    for (int i = 0; i < len; i++) {
        hash = (hash ^ (unsigned char)key[i]) * 1099511628211u;
    }
    size_t mask = sm->cap - 1;
    size_t i = (size_t)(hash ^ (hash >> 32)) & mask;
    while (sm->pairs[i].key
            && (sm->pairs[i].len != len || memcmp(sm->pairs[i].key, key, len))) {
        i = (i + 1) & mask;
    }
    return &sm->pairs[i];
}

void* str_map_get(const StrMap* sm, const char* key, int len) {
    return sm->cap ? slot(sm, key, len)->value : NULL;
}

void str_map_put(StrMap* sm, const char* key, int len, void* value) {
    if (2 * (sm->count + 1) > sm->cap) {
        StrMap grown = {NULL, sm->cap ? sm->cap * 2 : 16, sm->count};
        grown.pairs = calloc(grown.cap, sizeof(StrPair));
        for (size_t i = 0; i < sm->cap; i++) {
            if (sm->pairs[i].key) {
                *slot(&grown, sm->pairs[i].key, sm->pairs[i].len) = sm->pairs[i];
            }
        }
        free(sm->pairs);
        *sm = grown;
    }
    StrPair* pair = slot(sm, key, len);
    if (!pair->key) {
        sm->count++;
        pair->key = key;
        pair->len = len;
    }
    pair->value = value;
}

void str_map_free(StrMap* sm) {
    free(sm->pairs);
    *sm = (StrMap){0};
}
