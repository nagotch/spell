// spell の LLVM バックエンド用ランタイム。
//
// このファイルはコンパイラ本体にはリンクしない（src/Makefile が SRCS から外す）。
// ビルド時に固定した clang で runtime.ll へ変換して実行ファイルの隣へ置き、
// `spell --backend=llvm` が到達した関数だけをユーザ IR の後ろへ連結する
// （llvm_emit.c の append_runtime）。
//
// 約束事:
//  - 公開する関数は spell_ 接頭辞を付け、RT で修飾する（-O1 で未使用の定義が
//    消えないようにするため。連結時に internal へ書き換える）。
//  - noreturn な関数は名前が _error / _exit で終わること。連結時に
//    `noreturn cold` の属性を付け直す（属性グループは取り除くため）。
//  - 配列のレイアウトは現行のアセンブリ版と同じ。要素0を指すポインタを値とし、
//    その 16 バイト手前に容量、8 バイト手前に長さを置く。
//  - 参照型要素の配列には、出力器が型から選んだ複製・解放関数を渡す。

#include "../spell.h"
#include "../run.h"
#include "runtime_abi.h"
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <signal.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <unistd.h>

typedef int64_t i64;

#define RT __attribute__((used))
#define NORETURN __attribute__((noreturn, cold))

// ---- 開始時の設定 ----

// glibc は大きな free のたびにメモリを OS へ返し、次の確保でページを取り直す。
// 配列を繰り返し作るプログラムではこの取り直しがカーネル時間の大半を占めるので、
// main の先頭で返却を減らす。返却閾値は 64 MiB で、無制限にすると解放済みの大きな
// 作業領域がずっと常駐してピーク RSS が増える。mmap 閾値を小さく固定してはいけない
// （mallopt を呼ぶと閾値の自動調整が止まり、大きな配列を作り直すたびに取り直しになる）。
// glibc 以外では何もしない
RT void spell_malloc_init(void) {
#ifdef __GLIBC__
    mallopt(M_TRIM_THRESHOLD, 64 << 20);   // ヒープ末尾の空きが 64 MiB を超えたら返す
    mallopt(M_MMAP_THRESHOLD, 32 << 20);   // 32 MiB 未満はヒープから取る
    mallopt(M_TOP_PAD, 16 << 20);          // 16 MiB ずつ伸ばす
#endif
}

// ---- 実行時エラー（submit モード。stderr へ書いて終了コード 1） ----

static NORETURN void fail(const char* msg, size_t len) {
    ssize_t r = write(2, msg, len);
    (void)r;
    exit(1);
}

#define FAIL(m) fail(m "\n", sizeof(m))

RT NORETURN void spell_index_error(void) { FAIL("エラー: 添え字が範囲外です"); }
RT NORETURN void spell_shift_error(void) { FAIL("エラー: シフト量が負です"); }
RT NORETURN void spell_inf_error(void) { FAIL("エラー: inf の未定義演算です（inf - inf、inf * 0 など）"); }
RT NORETURN void spell_unpack_error(void) { FAIL("エラー: 分解代入の個数が一致しません"); }

// タプル確保カウンタ（SPELL_COUNT_TUPLE_ALLOCS でビルドしたときだけ使う）
static const i64* reported_counts;
static void (*exit_report)(void);

static void report_tuple_allocs(void) {
    static const char names[TUPLE_ALLOC_CATEGORY_COUNT][18] = {
        "literal", "independent_copy", "param_copy", "fill_copy", "capture_copy",
        "nested_copy", "array_elem_copy", "other_copy", "return_box", "boxed_store",
        "boundary_box",
    };
    for (int i = 0; i < TUPLE_ALLOC_CATEGORY_COUNT; i++) {
        dprintf(2, "spell tuple allocs: %s=%ld\n", names[i], (long)reported_counts[i]);
    }
}

RT void spell_tuple_count_start(const i64* counts) {
    if (reported_counts) return;
    reported_counts = counts;
    exit_report = report_tuple_allocs;
    atexit(report_tuple_allocs);
}

// fflush(NULL) してから _exit（現行の __rt_spell_exit と同じ）
RT NORETURN void spell_exit(i64 code) {
    if (exit_report) exit_report();
    fflush(NULL);
    _exit((int)code);
}

RT void* spell_record_alloc(i64 bytes) { return calloc(1, (size_t)bytes); }
RT void spell_record_free(void* record) { free(record); }
RT void spell_record_zero(void* record, i64 bytes) { memset(record, 0, (size_t)bytes); }
RT void spell_record_move(void* dest, const void* src, i64 bytes) {
    memmove(dest, src, (size_t)bytes);
}

// ---- クラス実体（value class の複製と enum 値を含む） ----
//
// 現行のアセンブリ版と同じくバンプアリーナから確保する。解放が証明された
// 実体は大きさ別の一覧へ戻して再利用する。大きな実体は calloc / free のまま

#define INST_ALIGN 16
#define INST_CLASSES 32  // 16 バイト刻みで 512 バイトまで
#define INST_CHUNK 65536

static char* inst_cur;
static char* inst_end;
static void* inst_free_list[INST_CLASSES];

static inline size_t inst_class(i64 bytes) {
    return bytes > 0 ? ((size_t)bytes - 1) / INST_ALIGN : 0;
}

RT void* spell_inst_alloc(i64 bytes) {
    size_t class = inst_class(bytes);
    if (class >= INST_CLASSES) return calloc(1, (size_t)bytes);
    size_t size = (class + 1) * INST_ALIGN;
    void* block = inst_free_list[class];
    if (block) {
        inst_free_list[class] = *(void**)block;
        return memset(block, 0, size);
    }
    if ((size_t)(inst_end - inst_cur) < size) {
        inst_cur = calloc(1, INST_CHUNK);
        inst_end = inst_cur + INST_CHUNK;
    }
    block = inst_cur;
    inst_cur += size;
    return block;
}

RT void spell_inst_free(void* record, i64 bytes) {
    size_t class = inst_class(bytes);
    if (class >= INST_CLASSES) {
        free(record);
        return;
    }
    *(void**)record = inst_free_list[class];
    inst_free_list[class] = record;
}

// ---- 呼び出し中の受け手 ----
//
// 受け手の実体の解放は、呼び出しから抜けるまで延ばす。ピンは後入れ先出しで
// 外すので、線形探索の表から墓標なしで消せる（後で入れた要素の探索列が、
// 先に消える要素を跨ぐことはない）

typedef struct {
    void* record;
    i64 dropped;
} Pin;

static Pin* pin_table;   // 大きさは 2 * pin_cap
static i64* pin_order;   // 積んだ順の表の位置
static i64 pin_count, pin_cap;

static i64 pin_slot(const void* record) {
    return (i64)((((uintptr_t)record >> 4) * 0x9E3779B97F4A7C15ull) >> 32) & (2 * pin_cap - 1);
}

static void pin_insert(void* record, i64 dropped, i64 order) {
    i64 i = pin_slot(record);
    while (pin_table[i].record) i = (i + 1) & (2 * pin_cap - 1);
    pin_table[i].record = record;
    pin_table[i].dropped = dropped;
    pin_order[order] = i;
}

static void pin_grow(void) {
    Pin* old = pin_table;
    i64* order = pin_order;
    pin_cap = pin_cap ? pin_cap * 2 : 16;
    pin_table = calloc((size_t)(2 * pin_cap), sizeof(Pin));
    pin_order = malloc((size_t)pin_cap * sizeof(i64));
    if (!pin_table || !pin_order) abort();
    for (i64 k = 0; k < pin_count; k++) pin_insert(old[order[k]].record, old[order[k]].dropped, k);
    free(old);
    free(order);
}

RT void spell_pin_push(void* record) {
    if (pin_count == pin_cap) pin_grow();
    pin_insert(record, 0, pin_count++);
}

// 解放しようとした実体がピンされていれば、記録して 1 を返す。同じ実体の
// ピンのうち、探索で先に見つかるのは先に積んだ方（外すのは後）
RT i64 spell_pin_hold(void* record) {
    if (!pin_count) return 0;
    for (i64 i = pin_slot(record); pin_table[i].record; i = (i + 1) & (2 * pin_cap - 1)) {
        if (pin_table[i].record == record) {
            pin_table[i].dropped = 1;
            return 1;
        }
    }
    return 0;
}

// 最後のピンを外し、延ばしていた解放があればその実体を返す
RT void* spell_pin_pop(void) {
    Pin* p = &pin_table[pin_order[--pin_count]];
    void* record = p->dropped ? p->record : NULL;
    p->record = NULL;
    return record;
}

// ---- 配列 ----

typedef struct {
    i64 cap;
    i64 len;
} ArrayHeader;

// 区間和を含むモジュールだけ、容量の手前に累積和のワードを持つ。
// IR 連結時の定数なので clang は使わないモジュールで分岐を消せる。
extern const unsigned char spell_rangesum_enabled;

static inline ArrayHeader* header_of(void* data) { return (ArrayHeader*)data - 1; }

static inline size_t cache_bytes(void) {
    return spell_rangesum_enabled ? sizeof(uintptr_t) : 0;
}

static inline void* array_block(ArrayHeader* h) { return (char*)h - cache_bytes(); }
static inline uintptr_t* cache_of(ArrayHeader* h) { return (uintptr_t*)h - 1; }

static inline void discard_cache(ArrayHeader* h, uintptr_t replacement) {
    uintptr_t* cache = cache_of(h);
    if (*cache > 1) {
        free((void*)*cache);
        *cache = replacement;
    } else if (replacement) {
        *cache = replacement;
    }
}

static inline void free_array_block(ArrayHeader* h) {
    if (spell_rangesum_enabled) discard_cache(h, 0);
    free(array_block(h));
}

// --debug と実行モードの実行位置。出力器が定義し、提出モードでは null
extern RunLocation* spell_location;
extern const char spell_user_file[];

// 配列の確保の失敗。要素数は n * times（times が 1 以外は、積が int を超えうる繰り返し）
static NORETURN void array_size_error(i64 n, i64 times) {
    if (n == 1) {   // 長さ 1 の繰り返しは回数がそのまま要素数
        n = times;
        times = 1;
    }
    dprintf(2, "エラー: 配列が大きすぎます（要素数 %ld", (long)n);
    if (times != 1) dprintf(2, "×%ld", (long)times);
    dprintf(2, "）");
    if (spell_location && spell_location->user_line) {
        dprintf(2, "（%s: %u行目）", spell_user_file, spell_location->user_line);
    }
    dprintf(2, "\n");
    exit(1);
}

// 確保する要素の総バイト数の上限（x86-64 の利用者空間の大きさ）。ヘッダを足しても
// size_t があふれない。clang は逃げない配列の malloc を消して成功とみなすので、
// 明らかに確保できない大きさは malloc の戻り値に頼らずここで止める
#define ARRAY_MAX_BYTES ((size_t)1 << 47)

// n * stride があふれないと分かっている確保
static inline void* block_alloc_sized(i64 n, i64 stride, int zero) {
    size_t prefix = cache_bytes();
    size_t bytes = prefix + sizeof(ArrayHeader) + (size_t)n * (size_t)stride;
    void* raw = zero ? calloc(1, bytes) : malloc(bytes);
    if (!raw) array_size_error(n, 1);
    ArrayHeader* h = (ArrayHeader*)((char*)raw + prefix);
    if (prefix) *cache_of(h) = 0;
    h->cap = n;
    h->len = n;
    return h + 1;
}

static inline void* block_alloc(i64 n, i64 stride, int zero) {
    if (n < 0) {
        n = 0;
    }
    size_t bytes;
    if (__builtin_mul_overflow((size_t)n, (size_t)stride, &bytes) || bytes > ARRAY_MAX_BYTES) {
        array_size_error(n, 1);
    }
    return block_alloc_sized(n, stride, zero);
}

// 長さ n・容量 n の未初期化の配列（n < 0 は空）
RT void* spell_array_alloc(i64 n, i64 stride) { return block_alloc(n, stride, 0); }
RT void* spell_array_zero(i64 n, i64 stride) { return block_alloc(n, stride, 1); }

RT void* spell_array_fill64(i64 n, i64 v) {
    i64* p = block_alloc(n, 8, 0);
    i64 len = header_of(p)->len;
    for (i64 i = 0; i < len; i++) {
        p[i] = v;
    }
    return p;
}

RT void* spell_array_fill32(i64 n, i64 v) {
    int32_t* p = block_alloc(n, 4, 0);
    i64 len = header_of(p)->len;
    for (i64 i = 0; i < len; i++) {
        p[i] = (int32_t)v;
    }
    return p;
}

RT void* spell_array_fill8(i64 n, i64 v) {
    unsigned char* p = block_alloc(n, 1, 0);
    memset(p, (int)v, (size_t)header_of(p)->len);
    return p;
}

// 範囲は型検査が 0 <= lo <= hi <= len に正規化して渡す
static void* array_slice(const void* data, i64 lo, i64 hi, size_t stride) {
    i64 len = hi - lo;
    void* result = block_alloc(len, stride, 0);
    if (len) {
        memcpy(result, (const char*)data + lo * stride, len * stride);
    }
    return result;
}

RT void* spell_int_array_slice(const i64* data, i64 lo, i64 hi) {
    return array_slice(data, lo, hi, sizeof(*data));
}

RT void* spell_int_array_repeat(i64* data, i64 count) {
    i64 len = header_of(data)->len;
    if (count <= 0 || len == 0) {
        return block_alloc(0, sizeof(*data), 0);
    }
    if (len == 1) {
        return spell_array_fill64(count, data[0]);
    }
    i64 total;
    if (__builtin_mul_overflow(len, count, &total)) array_size_error(len, count);
    i64* result = block_alloc(total, sizeof(*result), 0);
    memcpy(result, data, len * sizeof(*result));
    // 初期化済みの列を倍加し、最後は残りの長さだけコピーする
    for (i64 filled = len; filled < total;) {
        i64 rest = total - filled;
        i64 step = filled < rest ? filled : rest;
        memcpy(result + filled, result, step * sizeof(*result));
        filled += step;
    }
    return result;
}

// append の成長。新しいブロックへ移して返す（realloc は使わない。別名が宙に浮くため）。
// 容量は 2 倍（最小 8）。free_old のときだけ旧ブロックを解放する
RT void* spell_array_grow(void* data, i64 stride, i64 free_old) {
    ArrayHeader* old = header_of(data);
    i64 cap = old->cap * 2;
    if (cap < 8) {
        cap = 8;
    }
    // 確保できた容量の 2 倍なので、バイト数はあふれない
    void* result = block_alloc_sized(cap, stride, 0);
    ArrayHeader* h = header_of(result);
    h->len = old->len;
    if (spell_rangesum_enabled && *cache_of(old) == 1) *cache_of(h) = 1;
    memcpy(result, data, (size_t)old->len * (size_t)stride);
    if (free_old) {
        free_array_block(old);
    }
    return result;
}

// `a += b` の追記。b の要素のバイト列を a の末尾へ写し、a の位置を返す。所有する
// 要素は呼び出し側が先に複製した b を渡す。b は a 自身でもよいので、長さを先に
// 読む。容量は足りなければ 2 倍以上に広げる（append と同じく realloc は使わず、
// free_old のときだけ旧ブロックを解放する）
RT void* spell_array_extend(void* data, void* source, i64 stride, i64 free_old) {
    ArrayHeader* h = header_of(data);
    i64 len = h->len, added = header_of(source)->len;
    if (added == 0) return data;
    // 2 つの長さはどちらも確保済みの配列のものなので、和はあふれない
    i64 total = len + added;
    if (total > h->cap) {
        i64 cap = h->cap * 2;
        if (cap < total) cap = total;
        if (cap < 8) cap = 8;
        void* result = block_alloc(cap, stride, 0);
        if (spell_rangesum_enabled && *cache_of(h) == 1) *cache_of(header_of(result)) = 1;
        memcpy(result, data, (size_t)len * (size_t)stride);
        if (source == data) source = result;
        if (free_old) free_array_block(h);
        data = result;
        h = header_of(data);
    } else if (spell_rangesum_enabled) {
        discard_cache(h, 0);
    }
    memcpy((char*)data + len * stride, source, (size_t)added * (size_t)stride);
    h->len = total;
    return data;
}

// 配列の構造複製（cap = len）。depth は内側の配列をあと何段複製するか、
// stride は最も内側の要素の幅
RT void* spell_array_copy(void* data, i64 depth, i64 stride) {
    if (!data) {
        return data;
    }
    i64 len = header_of(data)->len;
    if (depth == 0) {
        void* r = block_alloc(len, stride, 0);
        memcpy(r, data, (size_t)len * (size_t)stride);
        return r;
    }
    void** r = block_alloc(len, 8, 0);
    void** src = data;
    for (i64 i = 0; i < len; i++) {
        r[i] = spell_array_copy(src[i], depth - 1, stride);
    }
    return r;
}

RT void spell_array_free(void* data, i64 depth) {
    if (!data) {
        return;
    }
    ArrayHeader* h = header_of(data);
    if (depth > 0) {
        void** elements = data;
        for (i64 i = 0; i < h->len; i++) {
            spell_array_free(elements[i], depth - 1);
        }
    }
    free_array_block(h);
}

typedef void* (*CopyValue)(void*);
typedef void (*DropValue)(void*);

RT void* spell_array_copy_ref(void** data, CopyValue copy) {
    if (!data) return NULL;
    i64 len = header_of(data)->len;
    void** result = block_alloc(len, sizeof(*result), 0);
    for (i64 i = 0; i < len; i++) {
        result[i] = copy(data[i]);
    }
    return result;
}

RT void spell_array_drop_ref(void** data, DropValue drop) {
    if (!data) return;
    ArrayHeader* header = header_of(data);
    for (i64 i = 0; i < header->len; i++) {
        drop(data[i]);
    }
    free_array_block(header);
}

RT i64 spell_array_shrink(void* data, DropValue drop) {
    ArrayHeader* h = header_of(data);
    if (h->len > 0) {
        h->len--;
        if (spell_rangesum_enabled) discard_cache(h, 0);
        if (drop) {
            drop(((void**)data)[h->len]);
        }
    }
    return 0;
}

RT void* spell_array_fill_ref(i64 n, void* value, CopyValue copy) {
    void** result = block_alloc(n, sizeof(*result), 0);
    for (i64 i = 0; i < n; i++) {
        result[i] = copy(value);
    }
    return result;
}

RT void* spell_array_fill_record(i64 n, void* value, i64 stride) {
    char* result = block_alloc(n, stride, 0);
    for (i64 i = 0; i < n; i++) {
        memcpy(result + i * stride, value, (size_t)stride);
    }
    return result;
}

RT i64 spell_char_array_eq(void* a, void* b) {
    i64 n = header_of(a)->len;
    return n == header_of(b)->len && memcmp(a, b, (size_t)n) == 0;
}

RT i64 spell_int_array_eq(i64* a, i64* b) {
    i64 n = header_of(a)->len;
    return n == header_of(b)->len && memcmp(a, b, (size_t)n * sizeof(*a)) == 0;
}

RT i64 spell_int_array_lt(i64* a, i64* b) {
    i64 na = header_of(a)->len, nb = header_of(b)->len;
    i64 n = na < nb ? na : nb;
    for (i64 i = 0; i < n; i++) {
        if (a[i] != b[i]) return a[i] < b[i];
    }
    return na < nb;
}

RT i64 spell_int_array_count(i64* data, i64 value) {
    i64 count = 0, n = header_of(data)->len;
    for (i64 i = 0; i < n; i++) {
        count += data[i] == value;
    }
    return count;
}

RT i64 spell_int_array_contains(i64* data, i64 value) {
    i64 n = header_of(data)->len;
    for (i64 i = 0; i < n; i++) {
        if (data[i] == value) return 1;
    }
    return 0;
}

RT i64 spell_int_array_sum(i64* data) {
    uint64_t sum = 0;
    i64 n = header_of(data)->len;
    for (i64 i = 0; i < n; i++) {
        sum += (uint64_t)data[i];
    }
    return (i64)sum;
}

static inline i64 array_extreme(i64* data, i64 best, bool min) {
    i64 n = header_of(data)->len;
    for (i64 i = 1; i < n; i++) {
        if (min ? data[i] < best : data[i] > best) best = data[i];
    }
    return best;
}

RT i64 spell_int_array_min(i64* data, i64 initial) { return array_extreme(data, initial, true); }
RT i64 spell_int_array_max(i64* data, i64 initial) { return array_extreme(data, initial, false); }

RT void* spell_int_array_rev(i64* data) {
    i64 n = header_of(data)->len;
    i64* result = block_alloc(n, sizeof(*result), 0);
    for (i64 i = 0; i < n; i++) {
        result[i] = data[n - 1 - i];
    }
    return result;
}

RT void* spell_int_array_add(i64* a, i64* b) {
    i64 na = header_of(a)->len, nb = header_of(b)->len;
    i64* result = block_alloc(na + nb, sizeof(*result), 0);
    memcpy(result, a, (size_t)na * sizeof(*result));
    memcpy(result + na, b, (size_t)nb * sizeof(*result));
    return result;
}

// [int] の整列（8bit ごとの基数ソート）。等しい値は区別できないので、
// 手順は観測できない。作業用に要素数 × 8 B を一時的に確保する
RT void spell_int_sort(i64* a) {
    i64 n = header_of(a)->len;
    // 比べて終わる短い列は挿入ソート
    if (n <= 64) {
        if (spell_rangesum_enabled) discard_cache(header_of(a), 0);
        for (i64 i = 1; i < n; i++) {
            i64 v = a[i], j = i - 1;
            while (j >= 0 && v < a[j]) {
                a[j + 1] = a[j];
                j--;
            }
            a[j + 1] = v;
        }
        return;
    }
    // 昇順の列は何もせず、降順の列は反転して終える（比較ソートの方が速く
    // 終わる並びを作らない）。全要素で同じ値のバイトは読み飛ばせる
    uint64_t varying = 0;
    int ascending = 1, descending = 1;
    for (i64 i = 1; i < n; i++) {
        varying |= (uint64_t)(a[i] ^ a[0]);
        ascending &= a[i - 1] <= a[i];
        descending &= a[i - 1] >= a[i];
    }
    if (ascending) return;
    if (spell_rangesum_enabled) discard_cache(header_of(a), 0);
    if (descending) {
        for (i64 i = 0, j = n - 1; i < j; i++, j--) {
            i64 v = a[i];
            a[i] = a[j];
            a[j] = v;
        }
        return;
    }
    i64* work = malloc((size_t)n * sizeof(*work));
    if (!work) array_size_error(n, 1);
    i64 *from = a, *to = work;
    for (int shift = 0; shift < 64; shift += 8) {
        if (!(varying >> shift & 255)) continue;
        // 最上位のバイトは符号ビットを反転して、負の値を先に並べる
        unsigned flip = shift == 56 ? 128 : 0;
        i64 pos[256];
        memset(pos, 0, sizeof(pos));
        for (i64 i = 0; i < n; i++) pos[((uint64_t)from[i] >> shift & 255) ^ flip]++;
        i64 sum = 0;
        for (int k = 0; k < 256; k++) {
            i64 count = pos[k];
            pos[k] = sum;
            sum += count;
        }
        for (i64 i = 0; i < n; i++) {
            i64 v = from[i];
            to[pos[((uint64_t)v >> shift & 255) ^ flip]++] = v;
        }
        i64* next = from;
        from = to;
        to = next;
    }
    if (from != a) memcpy(a, from, (size_t)n * sizeof(*a));
    free(work);
}

// Return the stable ordering of the original element indices. Only indices
// move here, so the caller retains the usual copy and release rules for T.
RT void* spell_int_key_order(const i64* keys) {
    i64 n = ((const ArrayHeader*)keys - 1)->len;
    i64* order = block_alloc(n, sizeof(*order), 0);
    if (n == 0) return order;
    order[0] = 0;
    uint64_t varying = 0;
    int ascending = 1, descending = 1;
    for (i64 i = 1; i < n; i++) {
        order[i] = i;
        varying |= (uint64_t)(keys[i] ^ keys[0]);
        ascending &= keys[i - 1] <= keys[i];
        descending &= keys[i - 1] >= keys[i];
    }
    if (ascending) return order;
    if (descending) {
        // Reverse the runs of equal keys, keeping the order inside each run.
        i64 out = 0;
        for (i64 hi = n; hi > 0;) {
            i64 lo = hi - 1;
            while (lo > 0 && keys[lo - 1] == keys[hi - 1]) lo--;
            for (i64 i = lo; i < hi; i++) order[out++] = i;
            hi = lo;
        }
        return order;
    }
    if (n <= 64) {
        for (i64 i = 1; i < n; i++) {
            i64 key = keys[i], j = i;
            while (j > 0 && key < keys[order[j - 1]]) {
                order[j] = order[j - 1];
                j--;
            }
            order[j] = i;
        }
        return order;
    }

    i64* work = malloc((size_t)n * sizeof(*work));
    if (!work) array_size_error(n, 1);
    i64 *from = order, *to = work;
    for (int shift = 0; shift < 64; shift += 8) {
        if (!(varying >> shift & 255)) continue;
        unsigned flip = shift == 56 ? 128 : 0;
        i64 pos[256] = {0};
        // The histogram is independent of the current permutation.
        for (i64 i = 0; i < n; i++) {
            pos[((uint64_t)keys[i] >> shift & 255) ^ flip]++;
        }
        i64 sum = 0;
        for (int digit = 0; digit < 256; digit++) {
            i64 count = pos[digit];
            pos[digit] = sum;
            sum += count;
        }
        for (i64 i = 0; i < n; i++) {
            i64 index = from[i];
            unsigned digit = ((uint64_t)keys[index] >> shift & 255) ^ flip;
            to[pos[digit]++] = index;
        }
        i64* next = from;
        from = to;
        to = next;
    }
    if (from != order) memcpy(order, from, (size_t)n * sizeof(*order));
    free(work);
    return order;
}

// parts の count 個の配列を順に連結する。要素は値そのもので、バイト列を写す
RT void* spell_array_concat(void** parts, i64 count, i64 stride) {
    i64 total = 0;
    for (i64 i = 0; i < count; i++) {
        total += header_of(parts[i])->len;
    }
    char* result = block_alloc(total, stride, 0);
    char* out = result;
    for (i64 i = 0; i < count; i++) {
        size_t bytes = (size_t)header_of(parts[i])->len * (size_t)stride;
        memcpy(out, parts[i], bytes);
        out += bytes;
    }
    return result;
}

// Dict の衝突攻撃対策に混ぜる値。AT_RANDOM の前半はスタック保護の canary に
// 使われるので、後半の 8 バイトを読む
RT i64 spell_hash_seed(void) {
    i64 seed;
    memcpy(&seed, (const char*)getauxval(AT_RANDOM) + 8, sizeof(seed));
    return seed;
}

RT i64 spell_int_array_hash(i64* data) {
    uint64_t h = 5381;
    i64 n = header_of(data)->len;
    for (i64 i = 0; i < n; i++) {
        h = h * 1000000007 + (uint64_t)data[i];
    }
    return (i64)h;
}

RT void spell_rangesum_invalidate(void* data) {
    if (data) discard_cache(header_of(data), 0);
}

RT void spell_rangesum_disable(void* data) {
    if (data) discard_cache(header_of(data), 1);
}

RT i64 spell_rangesum(i64* data, i64 lo, i64 hi, i64 inclusive) {
    ArrayHeader* h = header_of(data);
    i64 n = h->len;
    if (lo < 0) lo += n;
    if (hi < 0) hi += n;
    if (lo < 0) lo = 0;
    if (hi > n) hi = n;
    if (inclusive && hi < n) hi++;
    if (hi <= lo) return 0;
    uintptr_t* cache = cache_of(h);
    if (*cache == 1) {
        uint64_t sum = 0;
        for (i64 i = lo; i < hi; i++) sum += (uint64_t)data[i];
        return (i64)sum;
    }
    uint64_t* sums = (uint64_t*)*cache;
    if (!sums) {
        sums = malloc(((size_t)n + 1) * sizeof(*sums));
        if (!sums) array_size_error(n, 1);
        sums[0] = 0;
        for (i64 i = 0; i < n; i++) sums[i + 1] = sums[i] + (uint64_t)data[i];
        *cache = (uintptr_t)sums;
    }
    return (i64)(sums[hi] - sums[lo]);
}

// 記述子の部分木を右へ進めながら、対応する値の配列を番兵化する。
RT const int32_t* spell_rangesum_disable_nested(void* data, const int32_t* shape) {
    switch (*shape++) {
        case RS_INT_ARRAY:
            spell_rangesum_disable(data);
            return shape;
        case RS_ARRAY:
            if (data) {
                void** values = data;
                i64 len = header_of(data)->len;
                for (i64 i = 0; i < len; i++) spell_rangesum_disable_nested(values[i], shape);
            }
            return spell_rangesum_disable_nested(NULL, shape);
        case RS_ADDR:
            return spell_rangesum_disable_nested(data ? *(void**)data : NULL, shape);
        case RS_RECORD: {
            int count = *shape++;
            for (int i = 0; i < count; i++) {
                int off = *shape++;
                void* value = data ? *(void**)((char*)data + off) : NULL;
                shape = spell_rangesum_disable_nested(value, shape);
            }
            return shape;
        }
    }
    return shape;
}

// ---- 算術 ----

// 冪乗（繰り返し二乗法）。指数が負なら 0、指数 0 なら 1（0 ** 0 も 1）。
// 提出モードの溢れは回り込み
RT i64 spell_pow(i64 base, i64 exp) {
    if (exp < 0) {
        return 0;
    }
    uint64_t result = 1;
    uint64_t b = (uint64_t)base;
    while (exp > 0) {
        if (exp & 1) {
            result *= b;
        }
        b *= b;
        exp >>= 1;
    }
    return (i64)result;
}

// inf 型（±INF = ±2^62 で飽和する整数の拡張）
#define INF ((i64)1 << 62)

static inline i64 clamp_inf(i64 x) { return x > INF ? INF : x < -INF ? -INF : x; }
static inline int is_inf(i64 x) { return x == INF || x == -INF; }

RT i64 spell_widen(i64 x) { return clamp_inf(x); }

RT void* spell_widen_array(i64* data) {
    i64 n = header_of(data)->len;
    i64* result = block_alloc(n, sizeof(*result), 0);
    for (i64 i = 0; i < n; i++) {
        result[i] = clamp_inf(data[i]);
    }
    return result;
}

RT i64 spell_inf_add(i64 a, i64 b) {
    if (is_inf(a)) {
        if (b == -a) spell_inf_error();
        return a;
    }
    if (is_inf(b)) {
        return b;
    }
    return clamp_inf(a + b);
}

RT i64 spell_inf_sub(i64 a, i64 b) {
    if (is_inf(a)) {
        if (b == a) spell_inf_error();
        return a;
    }
    if (is_inf(b)) {
        return -b;
    }
    return clamp_inf(a - b);
}

RT i64 spell_inf_mul(i64 a, i64 b) {
    if (a == 0 || b == 0) {
        if (is_inf(a) || is_inf(b)) spell_inf_error();
        return 0;
    }
    i64 r;
    if (__builtin_mul_overflow(a, b, &r)) {
        return ((a < 0) != (b < 0)) ? -INF : INF;
    }
    return clamp_inf(r);
}

// 床除算・Python 式の剰余（除数と同じ符号）
static inline i64 floor_div(i64 a, i64 b) {
    i64 q = a / b;
    i64 r = a % b;
    return (r != 0 && ((r ^ b) < 0)) ? q - 1 : q;
}

static inline i64 floor_mod(i64 a, i64 b) {
    i64 r = a % b;
    return (r != 0 && ((r ^ b) < 0)) ? r + b : r;
}

RT i64 spell_inf_div(i64 a, i64 b) {
    if (is_inf(b)) {
        if (is_inf(a)) spell_inf_error();
        return 0;
    }
    if (is_inf(a) && b != 0) {
        return ((a < 0) != (b < 0)) ? -INF : INF;
    }
    return floor_div(a, b);
}

RT i64 spell_inf_mod(i64 a, i64 b) {
    if (is_inf(b)) {
        if (is_inf(a)) spell_inf_error();
        return a;
    }
    return floor_mod(a, b);
}

// ---- 入出力 ----

RT i64 spell_getchar(void) { return getchar(); }

// 10 進表記を buf の末尾から書き、先頭の位置を返す
static char* int_digits(char* end, i64 n) {
    uint64_t u = n < 0 ? 0 - (uint64_t)n : (uint64_t)n;
    char* p = end;
    do {
        *--p = (char)('0' + u % 10);
        u /= 10;
    } while (u);
    if (n < 0) {
        *--p = '-';
    }
    return p;
}

RT i64 spell_print_int(i64 n) {
    char buf[32];
    char* end = buf + sizeof(buf) - 1;
    *end = 0;
    puts(int_digits(end, n));
    return 0;
}

RT i64 spell_print_int_nonl(i64 n) {
    char buf[32];
    char* end = buf + sizeof(buf);
    char* p = int_digits(end, n);
    fwrite(p, 1, (size_t)(end - p), stdout);
    return 0;
}

// str 実体: [0] = _chars（[char]）、[8] = 共有数
typedef struct {
    void* chars;
    i64 count;
} Str;

// 実体はアリーナから取る（現行のアセンブリ版と同じく、解放分は再利用する）
RT void* spell_str_alloc(void* chars) {
    Str* s = spell_inst_alloc(sizeof(Str));
    s->chars = chars;
    s->count = 1;
    return s;
}

RT void* spell_str_retain(Str* s) {
    if (s && s->count < STR_COUNT_IMMORTAL) {
        s->count++;
    }
    return s;
}

RT void spell_str_release(Str* s) {
    if (s && s->count < STR_COUNT_IMMORTAL && --s->count == 0) {
        spell_array_free(s->chars, 0);
        spell_inst_free(s, sizeof(Str));
    }
}

RT void* spell_str_slice(const Str* s, i64 lo, i64 hi) {
    return spell_str_alloc(array_slice(s->chars, lo, hi, 1));
}

RT void* spell_str_add(void* a, void* b) {
    i64 na = header_of(a)->len, nb = header_of(b)->len;
    char* chars = block_alloc(na + nb, 1, 0);
    memcpy(chars, a, (size_t)na);
    memcpy(chars + na, b, (size_t)nb);
    return spell_str_alloc(chars);
}

RT void* spell_str_join(void* sep, Str** parts) {
    i64 n = header_of(parts)->len, gap = header_of(sep)->len;
    i64 size = n > 0 ? (n - 1) * gap : 0;
    for (i64 i = 0; i < n; i++) {
        size += header_of(parts[i]->chars)->len;
    }
    char* chars = block_alloc(size, 1, 0);
    char* dest = chars;
    for (i64 i = 0; i < n; i++) {
        if (i && gap) {
            memcpy(dest, sep, (size_t)gap);
            dest += gap;
        }
        void* part = parts[i]->chars;
        i64 len = header_of(part)->len;
        memcpy(dest, part, (size_t)len);
        dest += len;
    }
    return spell_str_alloc(chars);
}

RT void spell_str_pin(Str* str) { str->count = STR_COUNT_IMMORTAL; }

RT void* spell_str_own(Str* str) {
    if (str->count == 1) return str;
    Str* result = spell_str_alloc(spell_array_copy(str->chars, 0, 1));
    spell_str_release(str);
    return result;
}

RT void* spell_str_append(Str* str, Str* suffix) {
    if (str->count != 1) {
        Str* result = spell_str_add(str->chars, suffix->chars);
        spell_str_release(str);
        return result;
    }
    char* data = str->chars;
    i64 old = header_of(data)->len, added = header_of(suffix->chars)->len;
    i64 len = old + added;
    if (len > header_of(data)->cap) {
        i64 cap = len < 12 ? 24 : len * 2;
        size_t prefix = cache_bytes();
        void* raw = realloc(array_block(header_of(data)), prefix + sizeof(ArrayHeader) + (size_t)cap);
        if (!raw) array_size_error(cap, 1);
        ArrayHeader* h = (ArrayHeader*)((char*)raw + prefix);
        h->cap = cap;
        str->chars = data = (char*)(h + 1);
    }
    memcpy(data + old, suffix->chars, (size_t)added);
    header_of(data)->len = len;
    return str;
}

RT void* spell_str_writeback(Str* str, Str** place, i64 index, i64 ch) {
    if (*place != str) return str;
    if (str->count != 2) {
        Str* result = spell_str_alloc(spell_array_copy(str->chars, 0, 1));
        result->count = 2;
        spell_str_release(str);
        spell_str_release(str);
        *place = str = result;
    }
    ((unsigned char*)str->chars)[index] = (unsigned char)ch;
    return str;
}

RT i64 spell_str_lt(void* a, void* b) {
    i64 na = header_of(a)->len, nb = header_of(b)->len;
    int cmp = memcmp(a, b, (size_t)(na < nb ? na : nb));
    return cmp < 0 || (cmp == 0 && na < nb);
}

RT i64 spell_str_starts_with(void* a, void* b) {
    i64 n = header_of(b)->len;
    return n <= header_of(a)->len && memcmp(a, b, (size_t)n) == 0;
}

RT i64 spell_str_ends_with(char* a, void* b) {
    i64 na = header_of(a)->len, nb = header_of(b)->len;
    return nb <= na && memcmp(a + na - nb, b, (size_t)nb) == 0;
}

static i64 find_chars(const char* chars, i64 n, const char* needle, i64 m) {
    if (m == 0) return 0;
    const char* start = chars;
    while (n >= m) {
        const char* candidate = memchr(chars, (unsigned char)needle[0], (size_t)(n - m + 1));
        if (!candidate) return -1;
        if (memcmp(candidate, needle, (size_t)m) == 0) return candidate - start;
        n -= candidate - chars + 1;
        chars = candidate + 1;
    }
    return -1;
}

RT i64 spell_str_find(char* chars, char* needle) {
    return find_chars(chars, header_of(chars)->len, needle, header_of(needle)->len);
}

RT i64 spell_str_count(char* chars, char* needle) {
    i64 n = header_of(chars)->len, m = header_of(needle)->len, count = 0;
    if (m == 0) return n + 1;
    if (m == 1) {
        for (i64 i = 0; i < n; i++) count += chars[i] == needle[0];
        return count;
    }
    for (i64 i = 0; i <= n - m;) {
        i64 match = find_chars(chars + i, n - i, needle, m);
        if (match < 0) break;
        i += match + m;
        count++;
    }
    return count;
}

RT void* spell_str_replace(char* chars, char* old, char* replacement) {
    i64 n = header_of(chars)->len, m = header_of(old)->len, r = header_of(replacement)->len;
    i64 count = spell_str_count(chars, old);
    i64 grown, size;
    if (__builtin_mul_overflow(count, r - m, &grown) || __builtin_add_overflow(n, grown, &size)) {
        array_size_error(count, r - m);
    }
    char* result = block_alloc(size, 1, 0);
    char* dest = result;
    if (m == 0) {
        memcpy(dest, replacement, (size_t)r);
        dest += r;
        for (i64 i = 0; i < n; i++) {
            *dest++ = chars[i];
            memcpy(dest, replacement, (size_t)r);
            dest += r;
        }
    } else {
        i64 i = 0;
        for (i64 j = 0; j < count; j++) {
            i64 match = find_chars(chars + i, n - i, old, m);
            memcpy(dest, chars + i, (size_t)match);
            dest += match;
            memcpy(dest, replacement, (size_t)r);
            dest += r;
            i += match + m;
        }
        memcpy(dest, chars + i, (size_t)(n - i));
    }
    return spell_str_alloc(result);
}

RT void* spell_str_mul(char* chars, i64 count) {
    i64 n = header_of(chars)->len;
    if (count <= 0 || n == 0) return spell_str_alloc(block_alloc(0, 1, 0));
    i64 total;
    if (__builtin_mul_overflow(n, count, &total)) array_size_error(n, count);
    char* result = block_alloc(total, 1, 0);
    memcpy(result, chars, (size_t)n);
    for (i64 filled = n; filled < total;) {
        i64 rest = total - filled;
        i64 step = filled < rest ? filled : rest;
        memcpy(result + filled, result, (size_t)step);
        filled += step;
    }
    return spell_str_alloc(result);
}

static inline void* str_ascii_case(unsigned char* chars, bool lower) {
    i64 n = header_of(chars)->len;
    unsigned char* result = block_alloc(n, 1, 0);
    unsigned char base = lower ? 'A' : 'a';
    for (i64 i = 0; i < n; i++) {
        unsigned char c = chars[i];
        result[i] = (unsigned)(c - base) < 26 ? c ^ 32 : c;
    }
    return spell_str_alloc(result);
}

RT void* spell_str_lower(unsigned char* chars) { return str_ascii_case(chars, true); }
RT void* spell_str_upper(unsigned char* chars) { return str_ascii_case(chars, false); }

static inline bool ascii_space(unsigned char c) { return c == ' ' || (c >= 9 && c <= 13); }

RT void* spell_str_strip(unsigned char* chars) {
    i64 lo = 0, hi = header_of(chars)->len;
    while (lo < hi && ascii_space(chars[lo])) lo++;
    while (lo < hi && ascii_space(chars[hi - 1])) hi--;
    return spell_str_alloc(array_slice(chars, lo, hi, 1));
}

RT void* spell_str_rev(char* chars) {
    i64 n = header_of(chars)->len;
    char* result = block_alloc(n, 1, 0);
    for (i64 i = 0; i < n; i++) result[i] = chars[n - 1 - i];
    return spell_str_alloc(result);
}

RT i64 spell_str_to_int(unsigned char* chars) {
    i64 i = 0, n = header_of(chars)->len;
    while (i < n && ascii_space(chars[i])) i++;
    bool negative = i < n && chars[i] == '-';
    if (i < n && (negative || chars[i] == '+')) i++;
    uint64_t value = 0;
    while (i < n && chars[i] >= '0' && chars[i] <= '9') {
        value = value * 10 + chars[i++] - '0';
    }
    return (i64)(negative ? 0 - value : value);
}

RT i64 spell_str_hash(unsigned char* chars) {
    uint64_t h = 5381;
    i64 n = header_of(chars)->len;
    for (i64 i = 0; i < n; i++) h = h * 1000000007 + chars[i];
    return (i64)h;
}

static const char* fstr_chars(FstrPart* part, Str* zero, i64* len) {
    if (part->kind == FSTR_INTEGER && part->value != 0) {
        char* end = part->digits + sizeof(part->digits);
        char* digits = int_digits(end, part->value);
        *len = end - digits;
        return digits;
    }
    Str* str = part->kind == FSTR_INTEGER ? zero : (Str*)(uintptr_t)part->value;
    *len = header_of(str->chars)->len;
    return str->chars;
}

RT void* spell_fstr(FstrPart* parts, i64 count, Str* zero) {
    i64 total = 0;
    for (i64 i = 0; i < count; i++) {
        i64 len;
        fstr_chars(&parts[i], zero, &len);
        total += len;
    }
    char* result = block_alloc(total, 1, 0);
    char* dest = result;
    for (i64 i = 0; i < count; i++) {
        i64 len;
        const char* chars = fstr_chars(&parts[i], zero, &len);
        memcpy(dest, chars, (size_t)len);
        dest += len;
        if (parts[i].kind == FSTR_OWNED_STR) spell_str_release((Str*)(uintptr_t)parts[i].value);
    }
    return spell_str_alloc(result);
}

RT void* spell_float_to_str(double value) {
    char buf[64];
    int len = snprintf(buf, sizeof(buf), "%.15g", value);
    char* chars = block_alloc(len, 1, 0);
    memcpy(chars, buf, (size_t)len);
    return spell_str_alloc(chars);
}

RT double spell_str_to_float(void* chars) {
    char buf[256];
    i64 len = header_of(chars)->len;
    if (len > (i64)sizeof(buf) - 1) {
        len = sizeof(buf) - 1;
    }
    memcpy(buf, chars, (size_t)len);
    buf[len] = 0;
    return strtod(buf, NULL);
}

RT void* spell_int_to_str(i64 n) {
    char buf[32];
    char* end = buf + sizeof(buf);
    char* p = int_digits(end, n);
    i64 len = end - p;
    void* chars = block_alloc(len, 1, 0);
    memcpy(chars, p, (size_t)len);
    return spell_str_alloc(chars);
}

// str の内容を stdout へ（改行なし）
RT i64 spell_print_str(void* chars) {
    i64 len = header_of(chars)->len;
    if (len) {
        fwrite(chars, 1, (size_t)len, stdout);
    }
    return 0;
}

RT i64 spell_stderr_chars(void* chars) {
    char* p = chars;
    size_t len = (size_t)header_of(chars)->len;
    while (len) {
        ssize_t n = write(2, p, len);
        if (n <= 0) break;
        p += n;
        len -= (size_t)n;
    }
    return p - (char*)chars;
}

extern int spell_program_argc;
extern char** spell_program_argv;

RT i64 spell_argc(void) { return spell_program_argc; }

RT void* spell_argv_chars(i64 index) {
    if (index < 0 || index >= spell_program_argc) return block_alloc(0, 1, 0);
    const char* arg = spell_program_argv[index];
    size_t len = strlen(arg);
    void* chars = block_alloc((i64)len, 1, 0);
    memcpy(chars, arg, len);
    return chars;
}

static FILE* open_chars_path(void* path, const char* mode) {
    size_t len = (size_t)header_of(path)->len;
    char* filename = malloc(len + 1);
    memcpy(filename, path, len);
    filename[len] = 0;
    FILE* file = fopen(filename, mode);
    free(filename);
    return file;
}

typedef struct {
    i64 ok;
    void* chars;
} FileResult;

RT void* spell_read_file_chars(void* path) {
    FileResult* result = malloc(sizeof(*result));
    FILE* file = open_chars_path(path, "rb");
    if (!file) {
        *result = (FileResult){0, block_alloc(0, 1, 0)};
        return result;
    }
    void* data = NULL;
    size_t cap = 0, len = 0;
    bool ok = true;
    for (;;) {
        if (len == cap) {
            cap = cap ? cap * 2 : 65536;
            void* grown = realloc(data, cap);
            if (!grown) {
                ok = false;
                break;
            }
            data = grown;
        }
        size_t n = fread((char*)data + len, 1, cap - len, file);
        if (n == 0) {
            ok = !ferror(file);
            break;
        }
        len += n;
    }
    fclose(file);
    if (!ok) len = 0;
    void* chars = block_alloc((i64)len, 1, 0);
    if (len) memcpy(chars, data, len);
    free(data);
    *result = (FileResult){ok, chars};
    return result;
}

RT i64 spell_write_file_chars(void* path, void* chars) {
    FILE* file = open_chars_path(path, "wb");
    if (!file) return 0;
    size_t len = (size_t)header_of(chars)->len;
    size_t written = fwrite(chars, 1, len, file);
    int closed = fclose(file);
    return written == len && closed == 0;
}

// 標準入力（fd 0）の全内容を [char] 配列として読む。配列の領域へ直接読み、
// 呼び出し側が番兵を 1 つ足しても伸長しないように、容量は長さより 1 多くする
RT void* spell_read_stdin_chars(void) {
    size_t head = cache_bytes() + sizeof(ArrayHeader);
    size_t used = 0, cap = 65536;
    char* raw = malloc(head + cap);
    for (;;) {
        if (used + 1 >= cap) {
            char* grown = realloc(raw, head + cap * 2);
            if (!grown) {
                break;
            }
            raw = grown;
            cap *= 2;
        }
        ssize_t r = read(0, raw + head + used, cap - used - 1);
        if (r <= 0) {
            break;
        }
        used += (size_t)r;
    }
    char* fitted = realloc(raw, head + used + 1);
    if (fitted) {
        raw = fitted;
        cap = used + 1;
    }
    ArrayHeader* h = (ArrayHeader*)(raw + cache_bytes());
    if (cache_bytes()) *cache_of(h) = 0;
    h->cap = (i64)cap;
    h->len = (i64)used;
    return h + 1;
}

// ---- --debug と実行モード ----
//
// 提出モードの IR（文字列定数の番号や宣言の順）を変えないよう、末尾にまとめる

// 位置つきの実行時エラー。prelude・標準ライブラリ内なら呼び出し元の行も出す
RT NORETURN void spell_debug_error(i64 kind, const char* file, i64 line, i64 from_prelude) {
    static const char* const messages[SPELL_ERR_COUNT] = {
        [SPELL_ERR_INDEX] = "エラー: 添え字が範囲外です",
        [SPELL_ERR_INF] = "エラー: inf の未定義演算です（inf - inf、inf * 0 など）",
        [SPELL_ERR_UNPACK] = "エラー: 分解代入の個数が一致しません",
        [SPELL_ERR_SHIFT] = "エラー: シフト量が負です",
        [SPELL_ERR_EMPTY_HEAP] = "エラー: 空の Heap は取り出し・参照できません",
        [SPELL_ERR_EMPTY_DEQUE] = "エラー: 空の Deque は取り出し・参照できません",
        [SPELL_ERR_EMPTY_ARRAY_MIN] = "エラー: 空の配列の min は取れません",
        [SPELL_ERR_EMPTY_ARRAY_MAX] = "エラー: 空の配列の max は取れません",
        [SPELL_ERR_EMPTY_ARRAY_POP] = "エラー: 空の配列の pop はできません",
        [SPELL_ERR_RANGE_STEP] = "エラー: Range.step の幅は正の整数でなければなりません",
        [SPELL_ERR_GRID_RAGGED] = "エラー: 行の長さがそろっていません",
        [SPELL_ERR_OVERFLOW] = "エラー: 整数がオーバーフローしました",
        [SPELL_ERR_DIV_ZERO] = "エラー: 0 で割れません",
        [SPELL_ERR_ASSERT] = "エラー: assert に失敗しました",
        [SPELL_ERR_RANGE] = "エラー: 配列要素の範囲外です",
    };
    dprintf(2, "%s（%s: %ld行目）\n", messages[kind], file, (long)line);
    if (from_prelude && spell_location->user_line) {
        dprintf(2, "呼び出し元: %s: %u行目\n", spell_user_file, spell_location->user_line);
    }
    exit(1);
}

// 実行モードの main の入口で、親が渡した共有メモリを実行位置の書き込み先にする
RT void spell_map_location(void) {
    static bool mapped;
    if (mapped) return;
    void* location = mmap(NULL, sizeof(RunLocation), PROT_WRITE, MAP_SHARED,
        SPELL_RUN_LOCATION_FD, 0);
    if (location == MAP_FAILED) FAIL("実行位置を共有できません");
    close(SPELL_RUN_LOCATION_FD);
    spell_location = location;
    mapped = true;
}

// 現行のアセンブリ版の idiv と同じく SIGFPE で止める（0 除算の検査を持たない inf の除算と、
// int の最小値 / -1）。実行モードでは親が位置つきで説明する
RT NORETURN void spell_fpe_error(void) {
    signal(SIGFPE, SIG_DFL);
    raise(SIGFPE);
    _exit(128 + SIGFPE);
}

// debug の冪乗。あふれたら位置つきで止める。最後の周では底の二乗をしない
// （それがあふれても結果は有効）
RT i64 spell_pow_debug(i64 base, i64 exp, const char* file, i64 line, i64 from_prelude) {
    if (exp < 0) return 0;
    i64 result = 1;
    while (exp > 0) {
        if ((exp & 1) && __builtin_mul_overflow(result, base, &result)) {
            spell_debug_error(SPELL_ERR_OVERFLOW, file, line, from_prelude);
        }
        exp >>= 1;
        if (exp && __builtin_mul_overflow(base, base, &base)) {
            spell_debug_error(SPELL_ERR_OVERFLOW, file, line, from_prelude);
        }
    }
    return result;
}

// debug の inf 演算は、位置を持つ呼び出し側で先に未定義の組を検査する
RT void spell_inf_check(i64 op, i64 a, i64 b, const char* file, i64 line, i64 from_prelude) {
    bool undefined = false;
    switch (op) {
        case SPELL_INF_ADD: undefined = is_inf(a) && b == -a; break;
        case SPELL_INF_SUB: undefined = is_inf(a) && b == a; break;
        case SPELL_INF_MUL: undefined = (a == 0 && is_inf(b)) || (b == 0 && is_inf(a)); break;
        default: undefined = is_inf(a) && is_inf(b); break;
    }
    if (undefined) spell_debug_error(SPELL_ERR_INF, file, line, from_prelude);
    if ((op == SPELL_INF_DIV || op == SPELL_INF_MOD) && b == 0) spell_fpe_error();
}
