// 解析用の子プロセスを起動し、結果をパイプで受け取る共通処理。
// 診断・意味トークン・ホバーが同じ手順（fork → パイプ → 待機）を使う。
// 子がタイムアウトを超えたら SIGKILL で止め、サーバーが固まらないようにする。
#define _POSIX_C_SOURCE 200809L
#include "lsp_internal.h"
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <sys/types.h>
#include <sys/wait.h>

// 1 回の解析に許す時間（ミリ秒）。環境変数 SPELL_LSP_TIMEOUT_MS で変えられる（テスト用）
#define LSP_DEFAULT_TIMEOUT_MS 5000

long lsp_child_timeout_ms(void) {
    const char* env = getenv("SPELL_LSP_TIMEOUT_MS");
    if (env && *env) {
        long v = strtol(env, NULL, 10);
        if (v > 0) {
            return v;
        }
    }
    return LSP_DEFAULT_TIMEOUT_MS;
}

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

typedef struct {
    LspChildFn fn;
    const void* arg;
    int out_fd;
} ChildCall;

static void child_call(void* p) {
    ChildCall* call = p;
    call->fn(call->arg, call->out_fd);
}

LspChildResult lsp_run_child(LspChildFn fn, const void* arg) {
    LspChildResult res = {0};
    int fds[2];
    if (pipe(fds) < 0) {
        res.status = LSP_CHILD_ERROR;
        return res;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        res.status = LSP_CHILD_ERROR;
        return res;
    }
    if (pid == 0) {
        close(fds[0]);
        ChildCall call = {fn, arg, fds[1]};
        spell_run_deep(child_call, &call);
        _exit(0);
    }
    close(fds[1]);
    long deadline = now_ms() + lsp_child_timeout_ms();
    Buf b = {0};
    bool timed_out = false;
    char chunk[16384];
    while (true) {
        long left = deadline - now_ms();
        if (left <= 0) {
            timed_out = true;
            break;
        }
        struct pollfd pfd = { fds[0], POLLIN, 0 };
        int pr = poll(&pfd, 1, left > 1000000 ? 1000000 : (int)left);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            continue; // 期限は上の now_ms で判定する
        }
        ssize_t n = read(fds[0], chunk, sizeof(chunk));
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break; // EOF: 子が書き終えて閉じた
        }
        buf_addn(&b, chunk, n);
    }
    close(fds[0]);
    if (timed_out) {
        kill(pid, SIGKILL);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        // シグナルで中断されたら待ち直す
    }
    res.data = b.data;
    res.len = b.len;
    if (timed_out) {
        res.status = LSP_CHILD_TIMEOUT;
    } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        res.status = LSP_CHILD_CRASH;
    } else {
        res.status = LSP_CHILD_OK;
    }
    return res;
}
