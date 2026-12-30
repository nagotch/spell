#include "spell.h"

// pm の key の枠。無ければ入るべき空き枠（key == NULL）
static PtrPair* slot(const PtrMap* pm, const void* key) {
    size_t mask = pm->cap - 1;
    size_t i = (size_t)(((uint64_t)(uintptr_t)key * 0x9E3779B97F4A7C15u) >> 32) & mask;
    while (pm->pairs[i].key && pm->pairs[i].key != key) {
        i = (i + 1) & mask;
    }
    return &pm->pairs[i];
}

void* ptr_map_get(const PtrMap* pm, const void* key) {
    return pm->cap ? slot(pm, key)->value : NULL;
}

void ptr_map_put(PtrMap* pm, const void* key, void* value) {
    if (2 * (pm->count + 1) > pm->cap) {
        PtrMap grown = {NULL, pm->cap ? pm->cap * 2 : 64, pm->count};
        grown.pairs = calloc(grown.cap, sizeof(PtrPair));
        for (size_t i = 0; i < pm->cap; i++) {
            if (pm->pairs[i].key) {
                *slot(&grown, pm->pairs[i].key) = pm->pairs[i];
            }
        }
        free(pm->pairs);
        *pm = grown;
    }
    PtrPair* pair = slot(pm, key);
    pm->count += !pair->key;
    *pair = (PtrPair){key, value};
}

void ptr_map_free(PtrMap* pm) {
    free(pm->pairs);
    *pm = (PtrMap){0};
}
