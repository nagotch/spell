#define _GNU_SOURCE
#include "spell.h"
#include "run.h"
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

enum { CACHE_LIMIT = 64, KEY_SIZE = 16, RUN_FAILURE = 125 };

static void os_error(const char* operation) {
    error_plain("%s: %s", operation, strerror(errno));
}

RunSource run_read_source(char* path) {
    FILE* file = fopen(path, "rb");
    if (!file) {
        error_plain("ファイル`%s`を開けませんでした", path);
    }
    char* text = NULL;
    size_t size = 0;
    FILE* buffer = open_memstream(&text, &size);
    if (!buffer) {
        os_error("ソース読み込み用のバッファを作成できません");
    }
    char chunk[8192];
    size_t count;
    while ((count = fread(chunk, 1, sizeof(chunk), file)) != 0) {
        if (fwrite(chunk, 1, count, buffer) != count) {
            os_error("ソースをバッファに書き込めません");
        }
    }
    if (ferror(file) || fclose(buffer) == EOF) {
        error_plain("ファイル`%s`を読み込めませんでした", path);
    }
    fclose(file);
    return (RunSource){path, text, size};
}

// FNV-1a. 文字列の境界を含めるため、各フィールドの長さも混ぜる。
static void hash_bytes(uint64_t* hash, const void* bytes, size_t size) {
    const unsigned char* p = bytes;
    for (size_t i = 0; i < size; i++) {
        *hash = (*hash ^ p[i]) * UINT64_C(1099511628211);
    }
}

static void hash_field(uint64_t* hash, const void* bytes, size_t size) {
    hash_bytes(hash, &size, sizeof(size));
    hash_bytes(hash, bytes, size);
}

// import 先（標準ライブラリを含む）の本文も出力を決める。
// パイプなど読み直せない入力は、本文だけをキーにする。
static void hash_imports(uint64_t* hash, RunSource source) {
    struct stat info;
    if (strstr(source.text, "import") && !stat(source.path, &info) && S_ISREG(info.st_mode)) {
        char* bundled = spell_bundle_program(source.path);
        hash_field(hash, bundled, strlen(bundled));
        free(bundled);
    }
}

static uint64_t cache_key(RunSource input, RunSource prelude, const char* backend,
        const char* part) {
    struct stat compiler;
    if (stat("/proc/self/exe", &compiler) < 0) {
        os_error("コンパイラの版を取得できません");
    }
    uint64_t version[] = {
        compiler.st_dev, compiler.st_ino, compiler.st_size,
        compiler.st_mtim.tv_sec, compiler.st_mtim.tv_nsec,
        compiler.st_ctim.tv_sec, compiler.st_ctim.tv_nsec,
    };
    uint64_t hash = UINT64_C(14695981039346656037);
    hash_field(&hash, version, sizeof(version));
    // バックエンドが違えば生成物も違う
    hash_field(&hash, backend, strlen(backend));
    // 後処理器・ランタイムも出力を決めるので、作り直されたら別のキーにする。
    if (stat(part, &compiler) < 0) {
        os_error(strcmp(backend, "llvm") ? "後処理器 asm-post が見つかりません"
            : "LLVM ランタイム runtime.ll が見つかりません"
                "（clang を PATH に入れて make し直すか、--backend=asm を指定してください）");
    }
    uint64_t part_version[] = {
        compiler.st_dev, compiler.st_ino, compiler.st_size,
        compiler.st_mtim.tv_sec, compiler.st_mtim.tv_nsec,
    };
    hash_field(&hash, part_version, sizeof(part_version));
    // 実行時エラーに埋め込まれる入力名もキーに含める。
    hash_field(&hash, input.path, strlen(input.path));
    hash_field(&hash, input.text, input.size);
    hash_field(&hash, prelude.text, prelude.size);
    hash_imports(&hash, input);
    hash_imports(&hash, prelude);
    const char* switches[] = {
        "SPELL_ASSERT_CALL_ALIGN", "SPELL_COUNT_TUPLE_ALLOCS",
        "SPELL_DISABLE_DICT_READ_FUSION", "SPELL_DISABLE_COMP_FUSION",
        "SPELL_DISABLE_DICT_APPEND_FUSION",
    };
    for (size_t i = 0; i < sizeof(switches) / sizeof(*switches); i++) {
        unsigned char enabled = getenv(switches[i]) != NULL;
        hash_field(&hash, &enabled, sizeof(enabled));
    }
    return hash;
}

typedef struct {
    char name[KEY_SIZE + 1];
    struct timespec used;
} CacheEntry;

static int newest_first(const void* a, const void* b) {
    const CacheEntry* left = a;
    const CacheEntry* right = b;
    if (left->used.tv_sec != right->used.tv_sec) {
        return left->used.tv_sec > right->used.tv_sec ? -1 : 1;
    }
    if (left->used.tv_nsec != right->used.tv_nsec) {
        return left->used.tv_nsec > right->used.tv_nsec ? -1 : 1;
    }
    return strcmp(left->name, right->name);
}

static void prune_cache(int dir, const char* current) {
    int scan = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR* files = scan < 0 ? NULL : fdopendir(scan);
    if (!files) {
        os_error("キャッシュを一覧できません");
    }
    CacheEntry* entries = NULL;
    size_t count = 0;
    size_t capacity = 0;
    struct dirent* item;
    while ((item = readdir(files))) {
        const char* name = item->d_name;
        if (strlen(name) != KEY_SIZE || strspn(name, "0123456789abcdef") != KEY_SIZE
                || (current && !strcmp(name, current))) {
            continue;
        }
        struct stat info;
        if (fstatat(dir, name, &info, AT_SYMLINK_NOFOLLOW) < 0 || !S_ISREG(info.st_mode)) {
            continue;
        }
        if (count == capacity) {
            capacity = capacity ? capacity * 2 : CACHE_LIMIT;
            CacheEntry* grown = realloc(entries, capacity * sizeof(*entries));
            if (!grown) {
                os_error("キャッシュの一覧を記録できません");
            }
            entries = grown;
        }
        entries[count].used = info.st_mtim;
        strcpy(entries[count++].name, name);
    }
    closedir(files);
    size_t limit = CACHE_LIMIT - (current != NULL);
    if (count > limit) {
        qsort(entries, count, sizeof(*entries), newest_first);
        while (count > limit) {
            if (unlinkat(dir, entries[--count].name, 0) < 0 && errno != ENOENT) {
                os_error("古いキャッシュを削除できません");
            }
        }
    }
    free(entries);
}

static char* pending_output;

static void remove_pending(void) {
    if (pending_output) {
        unlink(pending_output);
    }
}

int run_cached_binary(RunSource input, RunSource prelude, const char* backend, const char* part,
    void (*compile)(RunSource, RunSource, const char*)) {
    // XDG_CACHE_HOME は絶対パスのときだけ使う（仕様どおり相対パスは無視する）
    const char* xdg = getenv("XDG_CACHE_HOME");
    char* base;
    char* path;
    if (xdg && xdg[0] == '/') {
        base = strdup(xdg);
        if (!base) {
            os_error("キャッシュのパスを作成できません");
        }
    } else {
        const char* home = getenv("HOME");
        if (!home || home[0] != '/') {
            error_plain("キャッシュに使う絶対パスを HOME に指定してください");
        }
        if (asprintf(&base, "%s/.cache", home) < 0) {
            os_error("キャッシュのパスを作成できません");
        }
    }
    if (asprintf(&path, "%s/spell", base) < 0) {
        os_error("キャッシュのパスを作成できません");
    }
    if ((mkdir(base, 0700) < 0 && errno != EEXIST)
            || (mkdir(path, 0700) < 0 && errno != EEXIST)) {
        os_error("キャッシュディレクトリを作成できません");
    }
    int dir = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat info;
    if (dir < 0 || fstat(dir, &info) < 0) {
        os_error("キャッシュディレクトリを開けません");
    }
    if (info.st_uid != geteuid() || (info.st_mode & 0022)) {
        error_plain("キャッシュディレクトリは自分が所有し、他のユーザーから書き込めない必要があります");
    }
    int lock = openat(dir, ".lock", O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_RDWR, 0600);
    if (lock < 0 || flock(lock, LOCK_EX) < 0) {
        os_error("キャッシュをロックできません");
    }
    char key[KEY_SIZE + 1];
    snprintf(key, sizeof(key), "%016" PRIx64, cache_key(input, prelude, backend, part));
    int binary = openat(dir, key, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (binary < 0 && errno != ENOENT) {
        os_error("キャッシュされた実行ファイルを開けません");
    }
    prune_cache(dir, binary >= 0 ? key : NULL);
    if (binary < 0) {
        if (asprintf(&pending_output, "%s/.build-XXXXXX", path) < 0) {
            os_error("一時実行ファイルのパスを作成できません");
        }
        int pending = mkstemp(pending_output);
        if (pending < 0) {
            os_error("一時実行ファイルを作成できません");
        }
        close(pending);
        atexit(remove_pending);
        compile(input, prelude, pending_output);
        if (renameat(AT_FDCWD, pending_output, dir, key) < 0) {
            os_error("実行ファイルをキャッシュに移動できません");
        }
        free(pending_output);
        pending_output = NULL;
        binary = openat(dir, key, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (binary < 0) {
            os_error("実行ファイルを開けません");
        }
        prune_cache(dir, key);
    }
    if (fstat(binary, &info) < 0 || !S_ISREG(info.st_mode)) {
        error_plain("キャッシュの実行ファイルが通常のファイルではありません");
    }
    if (futimens(binary, NULL) < 0) {
        os_error("キャッシュの使用時刻を更新できません");
    }
    close(lock);
    close(dir);
    free(path);
    free(base);
    return binary;
}

static pid_t reap(pid_t child, int* status, int flags) {
    pid_t result;
    do {
        result = waitpid(child, status, flags);
    } while (result < 0 && errno == EINTR);
    return result;
}

// site が指す標準モジュールの表示名
static const char* site_module_name(uint32_t site) {
    unsigned index = (site >> SPELL_RUN_MODULE_SHIFT) & 0x7fu;
    return SPELL_RUN_MODULES[index < (unsigned)SPELL_RUN_NMODULES ? index : 0];
}

// 子プロセスが最後に実行していた位置を表示する
static void report_location(const volatile RunLocation* location, const char* path,
        const char* what) {
    uint32_t site = location->site;
    if (!site) {
        fprintf(stderr, "ソースの実行位置を取得できませんでした\n");
        return;
    }
    fprintf(stderr, "%s:%" PRIu32 " %s\n",
        site & SPELL_RUN_PRELUDE_BIT ? site_module_name(site) : path,
        site & SPELL_RUN_LINE_MASK, what);
    if ((site & SPELL_RUN_PRELUDE_BIT) && location->user_line) {
        fprintf(stderr, "呼び出し元: %s:%" PRIu32 "\n", path, location->user_line);
    }
}

int run_program(int binary, char** argv, struct timespec timeout) {
    int fd = memfd_create("spell-location", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, sizeof(RunLocation)) < 0) {
        os_error("実行位置の共有ファイルを作成できません");
    }
    const volatile RunLocation* location = mmap(NULL, sizeof(RunLocation),
        PROT_READ, MAP_SHARED, fd, 0);
    if (location == MAP_FAILED) {
        os_error("実行位置を共有できません");
    }
    if (binary == SPELL_RUN_LOCATION_FD) {
        int copy = fcntl(binary, F_DUPFD_CLOEXEC, 3);
        if (copy < 0) {
            os_error("実行ファイルの記述子を移動できません");
        }
        close(binary);
        binary = copy;
    }
    int timer = -1;
    if (timeout.tv_sec || timeout.tv_nsec) {
        timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
        struct itimerspec limit = {.it_value = timeout};
        if (timer < 0 || timerfd_settime(timer, 0, &limit, NULL) < 0) {
            os_error("実行タイマーを設定できません");
        }
    }
    fflush(NULL);
    pid_t parent = getpid();
    pid_t child = fork();
    if (child < 0) {
        os_error("実行用の子プロセスを作成できません");
    }
    if (child == 0) {
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != parent) {
            _exit(RUN_FAILURE);
        }
        if (dup2(fd, SPELL_RUN_LOCATION_FD) < 0
                || fcntl(SPELL_RUN_LOCATION_FD, F_SETFD, 0) < 0) {
            _exit(RUN_FAILURE);
        }
        fexecve(binary, argv, environ);
        fprintf(stderr, "実行ファイルを起動できません: %s\n", strerror(errno));
        _exit(RUN_FAILURE);
    }
    close(fd);
    close(binary);
    int status;
    if (timer >= 0) {
        int pidfd = syscall(SYS_pidfd_open, child, 0);
        struct pollfd events[] = {{pidfd, POLLIN, 0}, {timer, POLLIN, 0}};
        int ready = -1;
        if (pidfd >= 0) {
            do {
                ready = poll(events, 2, -1);
            } while (ready < 0 && errno == EINTR);
            close(pidfd);
        }
        close(timer);
        if (ready < 0) {
            int saved_errno = errno;
            kill(child, SIGKILL);
            reap(child, &status, 0);
            errno = saved_errno;
            os_error("実行終了を監視できません");
        }
        // タイマーと終了が同時に通知された場合は、実際の終了を優先する。
        pid_t result = reap(child, &status, events[1].revents ? WNOHANG : 0);
        if (result == 0) {
            int killed = kill(child, SIGKILL);
            result = reap(child, &status, 0);
            if (result > 0 && killed == 0 && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) {
                fprintf(stderr, "タイムアウト（%.9g 秒）\n",
                    timeout.tv_sec + timeout.tv_nsec / 1e9);
                report_location(location, argv[0], "で止まっていました");
                munmap((void*)location, sizeof(RunLocation));
                return 124;
            }
        }
        if (result < 0) {
            os_error("実行用の子プロセスを回収できません");
        }
    } else if (reap(child, &status, 0) < 0) {
        os_error("実行用の子プロセスを回収できません");
    }
    // シグナルで死んだ子は自分では何も表示できないので、ここで説明する。
    // 実行位置は文の単位なので、原因は断定しすぎない文面にする
    if (WIFSIGNALED(status) && (WTERMSIG(status) == SIGFPE || WTERMSIG(status) == SIGSEGV)) {
        fprintf(stderr, "実行時エラー: %s\n", WTERMSIG(status) == SIGFPE
            ? "0 で割ったか、商が int の範囲を超えました"
            : "不正なメモリアクセスです（深すぎる再帰によるスタックあふれの可能性があります）");
        report_location(location, argv[0], "の付近で発生しました");
    }
    munmap((void*)location, sizeof(RunLocation));
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
