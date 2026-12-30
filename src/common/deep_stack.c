// コンパイラの各パスは構文木を再帰で辿るので、長い `+` の連なりや `elif` は
// 深さがそのまま段数に比例する。既定の 8 MiB では数千段で落ちるため、
// 大きなスタックを持つスレッドで実行する。
#define _GNU_SOURCE
#include "spell.h"
#include <malloc.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#define DEEP_STACK_MAX (512UL << 20)
#define DEEP_STACK_MIN (16UL << 20)
// 大きな局所変数を持つ関数が 1 段で飛び越えないように広く取る
#define GUARD_SIZE (1UL << 20)

static char* guard_low;

typedef struct {
    void (*fn)(void*);
    void* arg;
} DeepCall;

// 使い切ってガード領域に触れたら、segfault ではなく利用者向けの文にする。
// それ以外の不正なアクセスは、既定の動作（異常終了）に任せる
static void on_segv(int sig, siginfo_t* info, void* context) {
    (void)context;
    char* addr = info->si_addr;
    if (addr >= guard_low && addr < guard_low + GUARD_SIZE) {
        static const char message[] = "エラー: 式や文の入れ子が深すぎます\n";
        ssize_t written = write(STDERR_FILENO, message, sizeof(message) - 1);
        (void)written;
        _exit(1);
    }
    signal(sig, SIG_DFL);
}

static void* deep_main(void* p) {
    DeepCall* call = p;
    // ハンドラ自身は別のスタックで動かす
    static char signal_stack[1 << 16];
    stack_t alt = {.ss_sp = signal_stack, .ss_size = sizeof(signal_stack)};
    struct sigaction action = {.sa_sigaction = on_segv, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    struct sigaction previous;
    bool installed = !sigaltstack(&alt, NULL) && !sigaction(SIGSEGV, &action, &previous);
    call->fn(call->arg);
    if (installed) {
        sigaction(SIGSEGV, &previous, NULL);
    }
    return NULL;
}

void spell_run_deep(void (*fn)(void*), void* arg) {
    size_t size = DEEP_STACK_MAX;
    // 仮想メモリに制限があるときは、ヒープの分を残す
    struct rlimit limit;
    if (!getrlimit(RLIMIT_AS, &limit) && limit.rlim_cur != RLIM_INFINITY
            && limit.rlim_cur / 4 < size) {
        size = limit.rlim_cur / 4;
    }
    DeepCall call = {fn, arg};
    // スレッド専用の malloc 領域は 64 MiB 単位で仮想メモリを予約する。
    // 同時に動くのは 1 本だけなので、メインの領域をそのまま使う
    mallopt(M_ARENA_MAX, 1);
    for (size &= ~(GUARD_SIZE - 1); size >= DEEP_STACK_MIN; size /= 2) {
        char* memory = mmap(NULL, size, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1, 0);
        if (memory == MAP_FAILED) {
            continue;
        }
        pthread_attr_t attr;
        pthread_t thread;
        bool started = !mprotect(memory, GUARD_SIZE, PROT_NONE) && !pthread_attr_init(&attr)
            && !pthread_attr_setstack(&attr, memory + GUARD_SIZE, size - GUARD_SIZE);
        guard_low = memory;
        started = started && !pthread_create(&thread, &attr, deep_main, &call);
        if (started) {
            pthread_join(thread, NULL);
        }
        munmap(memory, size);
        if (started) {
            return;
        }
    }
    // スレッドを作れない環境では、今のスタックで続ける
    fn(arg);
}
