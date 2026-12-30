#include "spell.h"
#include <stdarg.h>
#include <unistd.h>

// 現在処理中のソースとその名前。main.c と lsp.c の両方から使うため、
// 実体はここ（共通オブジェクト側）に置く
char* src;
char* src_name;

// spell_debug_mode and spell_prelude_src_name are stored in CompileContext

static long utf8_read(long i, long* cp);
static long char_width(long cp);

// エラーの回収（LSP サーバー用）。通常モードでは capture_enabled が
// false で、以下の分岐はすべて素通りする
ErrorDiag error_diags[ERROR_DIAG_MAX];
int error_diag_count;
ErrorDiag warning_diags[ERROR_DIAG_MAX];
int warning_diag_count;

// 次のエラー診断に付ける修正案。記録のたびに空に戻す
static ErrorFix pending_fixes[ERROR_FIX_MAX];
static int pending_fix_count;

void error_fix_add(const char* title, long start, long end, const char* text) {
    if (!ctx_current()->capture_enabled || pending_fix_count >= ERROR_FIX_MAX
            || strlen(title) >= sizeof(pending_fixes->title) || strlen(text) >= sizeof(pending_fixes->text)) {
        return;
    }
    ErrorFix* f = &pending_fixes[pending_fix_count++];
    strcpy(f->title, title);
    strcpy(f->text, text);
    f->start = start;
    f->end = end;
}

jmp_buf* error_capture_begin(void) {
    CompileContext* ctx = ctx_current();
    ctx->capture_enabled = true;
    ctx->capture_recover = NULL;
    ctx->capture_continue = false;
    error_diag_count = 0;
    warning_diag_count = 0;
    pending_fix_count = 0;
    return &ctx->capture_jmp;
}

void error_capture_end(void) {
    CompileContext* ctx = ctx_current();
    ctx->capture_enabled = false;
    ctx->capture_recover = NULL;
    ctx->capture_continue = false;
}

bool error_capture_enabled(void) {
    return ctx_current()->capture_enabled;
}

void error_capture_set_continue(bool enabled) {
    ctx_current()->capture_continue = enabled;
}

jmp_buf* error_capture_set_recover(jmp_buf* jb) {
    CompileContext* ctx = ctx_current();
    jmp_buf* prev = ctx->capture_recover;
    ctx->capture_recover = jb;
    return prev;
}

static void record_diag(ErrorDiag* diags, int* count, long start, long end,
                        bool has_pos, char* fmt, va_list ap) {
    if (*count >= ERROR_DIAG_MAX) {
        return;
    }
    ErrorDiag* d = &diags[(*count)++];
    vsnprintf(d->message, sizeof(d->message), fmt, ap);
    d->start = start;
    d->end = end;
    d->has_pos = has_pos;
    d->src = src;
    d->nfixes = 0;
    // 警告は修正案を持たない。次のエラーまで残す
    if (diags == error_diags) {
        d->nfixes = pending_fix_count;
        memcpy(d->fixes, pending_fixes, sizeof(ErrorFix) * (size_t)pending_fix_count);
        pending_fix_count = 0;
    }
}

static bool stderr_use_color(void) {
    if (!isatty(STDERR_FILENO)) {
        return false;
    }
    const char* no_color = getenv("NO_COLOR");
    if (no_color && no_color[0] != '\0') {
        return false;
    }
    const char* term = getenv("TERM");
    if (term && strcmp(term, "dumb") == 0) {
        return false;
    }
    return true;
}

static void print_diag_at(const char* label, long start, long end, char* fmt, va_list ap) {
    bool use_red = strcmp(label, "エラー") == 0 && stderr_use_color();
    long line = 1;
    long line_start = 0;
    for (long i = 0; i < start; i++) {
        if (src[i] == '\n') {
            line++;
            line_start = i + 1;
        }
    }
    long col = 1;
    for (long i = line_start; i < start; ) {
        long cp;
        i += utf8_read(i, &cp);
        col++;
    }

    if (use_red) {
        fprintf(stderr, "%s:%ld:%ld: \033[1;31m%s:\033[0m ", src_name, line, col, label);
    } else {
        fprintf(stderr, "%s:%ld:%ld: %s: ", src_name, line, col, label);
    }

    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");

    long line_end = line_start;
    while (src[line_end] != '\n' && src[line_end] != '\0') {
        line_end++;
    }
    fprintf(stderr, "%ld | ", line);
    long disp = 0;
    for (long i = line_start; i < line_end; ) {
        if (src[i] == '\t') {
            long n = 4 - (disp % 4);
            for (long k = 0; k < n; k++) {
                fputc(' ', stderr);
            }
            disp += n;
            i++;
        } else {
            long cp;
            long len = utf8_read(i, &cp);
            if (cp == 0xFFFD && len == 1) {
                fputs("\xEF\xBF\xBD", stderr);
            } else {
                fwrite(&src[i], 1, len, stderr);
            }
            disp += char_width(cp);
            i += len;
        }
    }
    fprintf(stderr, "\n");

    long digits = 1;
    for (long t = line; t >= 10; t /= 10) {
        digits++;
    }
    for (long k = 0; k < digits; k++) {
        fputc(' ', stderr);
    }
    fprintf(stderr, " | ");

    long udisp = 0;
    for (long i = line_start; i < start && i < line_end; ) {
        if (src[i] == '\t') {
            udisp += 4 - (udisp % 4);
            i++;
        } else {
            long cp;
            long len = utf8_read(i, &cp);
            udisp += char_width(cp);
            i += len;
        }
    }
    for (long k = 0; k < udisp; k++) {
        fputc(' ', stderr);
    }

    long w = 0;
    for (long i = start; i < end && i < line_end; ) {
        if (src[i] == '\t') {
            w += 4 - ((udisp + w) % 4);
            i++;
        } else {
            long cp;
            long len = utf8_read(i, &cp);
            w += char_width(cp);
            i += len;
        }
    }
    if (w == 0) {
        w = 1;
    }
    if (use_red) {
        fputs("\033[1;31m", stderr);
    }
    for (long k = 0; k < w; k++) {
        fputc('^', stderr);
    }
    if (use_red) {
        fputs("\033[0m", stderr);
    }
    fprintf(stderr, "\n");
}

// 警告はエラーの回収枠や検査の継続に影響させない。
void warning_at(long start, long end, char* fmt, ...) {
    for (int i = 0; i < warning_diag_count; i++) {
        ErrorDiag* d = &warning_diags[i];
        if (d->src == src && d->start == start && d->end == end) {
            return;
        }
    }
    va_list ap;
    va_start(ap, fmt);
    if (warning_diag_count < ERROR_DIAG_MAX) {
        va_list copy;
        va_copy(copy, ap);
        record_diag(warning_diags, &warning_diag_count, start, end, true, fmt, copy);
        va_end(copy);
    }
    if (!ctx_current()->capture_enabled) {
        print_diag_at("警告", start, end, fmt, ap);
    }
    va_end(ap);
}

// 注意: ここから longjmp することがあるため、呼び出し側（error_at 等）の
// va_end は実行されない場合がある。対象環境（gcc/glibc）では va_end は
// 無処理なので実害はないが、規格厳密には未定義寄りの使い方
static void capture_error(long start, long end, bool has_pos, char* fmt, va_list ap) {
    CompileContext* ctx = ctx_current();
    record_diag(error_diags, &error_diag_count, start, end, has_pos, fmt, ap);
    if (error_diag_count >= ERROR_DIAG_MAX) {
        // 上限に達したら暴走を防ぐためチェック全体を打ち切る
        longjmp(ctx->capture_jmp, 1);
    }
    if (ctx->capture_recover) {
        longjmp(*ctx->capture_recover, 1);
    }
    if (!ctx->capture_continue) {
        longjmp(ctx->capture_jmp, 1);
    }
    // 継続モードでは記録だけして呼び出し側へ戻る
}

void error_at(long start, long end, char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    error_at_v(start, end, fmt, ap);
    va_end(ap);
}

void error_at_v(long start, long end, char* fmt, va_list ap) {
    if (ctx_current()->capture_enabled) {
        capture_error(start, end, true, fmt, ap);
        // 継続モードでは capture_error から戻ってくる。その場合は
        // 表示も exit もせず、そのまま呼び出し側へ戻る
        return;
    }
    print_diag_at("エラー", start, end, fmt, ap);
    exit(1);
}

void error_plain(char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    error_plain_v(fmt, ap);
    va_end(ap);
}

void error_plain_v(char* fmt, va_list ap) {
    if (ctx_current()->capture_enabled) {
        capture_error(0, 0, false, fmt, ap);
        return;
    }
    if (stderr_use_color()) {
        fprintf(stderr, "\033[1;31mエラー:\033[0m ");
    } else {
        fprintf(stderr, "エラー: ");
    }
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    exit(1);
}

void error_internal(char* fmt, ...) {
    CompileContext* ctx = ctx_current();
    va_list ap;
    va_start(ap, fmt);
    if (ctx->capture_enabled) {
        // 内部エラーはどのモードでも致命的。診断として記録してから
        // チェック全体を打ち切る
        record_diag(error_diags, &error_diag_count, 0, 0, false, fmt, ap);
        longjmp(ctx->capture_jmp, 1);
    }
    fprintf(stderr, "内部エラー: ");
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
    fprintf(stderr, "プログラムではなくコンパイラ側の問題です\n");
    exit(1);
}

// src[i] の 1 文字を読み、バイト数を返す。不正な UTF-8 は 1 バイトを U+FFFD とする
static long utf8_read(long i, long* cp) {
    const unsigned char* s = (const unsigned char*)&src[i];
    int len = utf8_seq_len(&src[i]);
    if (len == 1) {
        *cp = s[0] < 0x80 ? s[0] : 0xFFFD;
        return 1;
    }
    *cp = s[0] & (0x7F >> len);
    for (int k = 1; k < len; k++) {
        *cp = *cp << 6 | (s[k] & 0x3F);
    }
    return len;
}

static long char_width(long cp) {
    if ((cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0x9FFF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE30 && cp <= 0xFE6F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) || cp >= 0x20000) {
        return 2;
    }
    return 1;
}
