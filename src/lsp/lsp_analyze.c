// 文書 1 版ぶんの解析。子プロセスを 1 回だけ起こし、診断・意味トークン・
// シンボル表をまとめて受け取る。親はこの結果を文書の版ごとに持ち、
// semanticTokens と hover には fork せずに答える。
//
// 子の出力は区切り（種類と長さ）の並びで、診断 → 意味トークン → シンボル表
// → 計算量の順に書く。後の段で子が落ちたり時間切れになっても、書き終えた
// 区切りはそのまま使える。
#define _POSIX_C_SOURCE 200809L
#include "lsp_diagnostics.h"
#include "lsp_internal.h"
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>

typedef struct {
    int32_t tag;
    int32_t pad;
    int64_t len;
} SectionHeader;

static void write_fd(int fd, const void* data, long len) {
    const char* p = data;
    while (len > 0) {
        ssize_t n = write(fd, p, (size_t)len);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        p += n;
        len -= n;
    }
}

void lsp_write_section(int fd, int tag, const void* data, long len) {
    SectionHeader h = { tag, 0, len };
    write_fd(fd, &h, sizeof(h));
    write_fd(fd, data, len);
}

// 型検査が集めた診断を、位置＋メッセージで重複を取り除いて結果へ移す
static void build_diagnostics(CheckResult* res, const char* copy) {
    for (int i = 0; i < error_diag_count; i++) {
        ErrorDiag* d = &error_diags[i];
        OneDiag od;
        memset(&od, 0, sizeof(od));
        od.severity = 1;
        // 同じ大きさの終端済みバッファなので丸ごと写す
        _Static_assert(sizeof(od.message) == sizeof(d->message), "diagnostic message size");
        memcpy(od.message, d->message, sizeof(od.message));
        // 修正案は本文への編集なので、診断が利用者の本文を指すときだけ使う
        if (d->has_pos && d->src == copy) {
            od.nfixes = d->nfixes;
            memcpy(od.fixes, d->fixes, sizeof(od.fixes));
        }
        // 位置が利用者のソースを指している場合だけ範囲を変換する。
        // prelude 由来のエラーは先頭に出す
        if (d->has_pos && d->src == copy) {
            long so = d->start;
            long eo = d->end;
            long text_len = (long)strlen(copy);
            if (so < 0) {
                so = 0;
            }
            if (so > text_len) {
                so = text_len;
            }
            if (eo <= so) {
                eo = so + (so < text_len ? utf8_seq_len(copy + so) : 0);
            }
            if (eo > text_len) {
                eo = text_len;
            }
            if (so == text_len) {
                // ファイル末尾を指す範囲（EOF トークンへのエラー等）。
                // 末尾オフセットは、本文が改行で終わっていると「最終行の
                // 次の行」の先頭へ変換されてしまい、エディタの行モデルに
                // 存在しない位置になる（実際、エディタ側で先頭へ丸められて
                // 表示された）。また幅ゼロの範囲は下線が描かれないことが
                // ある。そのため、最終行の最後の1文字を指す範囲に直す。
                // 末尾の改行は最終行の終端として扱い、最終行が空なら
                // その行の先頭を指す幅ゼロのままにする
                long end_off = text_len;
                if (end_off > 0 && copy[end_off - 1] == '\n') {
                    end_off--;
                }
                od.end_off = end_off;
                od.start_off = end_off;
                if (end_off > 0 && copy[end_off - 1] != '\n') {
                    long prev = end_off - 1;
                    while (prev > 0 && ((unsigned char)copy[prev] & 0xC0) == 0x80) {
                        prev--;
                    }
                    od.start_off = prev;
                }
            } else {
                od.start_off = so;
                od.end_off = eo;
            }
        }
        bool dup = false;
        for (int j = 0; j < res->count; j++) {
            OneDiag* e = &res->diags[j];
            if (e->start_off == od.start_off && e->end_off == od.end_off
                    && !strcmp(e->message, od.message)) {
                dup = true;
                break;
            }
        }
        if (!dup && res->count < ERROR_DIAG_MAX) {
            res->diags[res->count++] = od;
        }
    }
    for (int i = 0; i < warning_diag_count && res->count < ERROR_DIAG_MAX; i++) {
        const ErrorDiag* d = &warning_diags[i];
        if (d->src != copy) {
            continue;
        }
        OneDiag* od = &res->diags[res->count++];
        od->severity = 2;
        memcpy(od->message, d->message, sizeof(od->message));
        od->start_off = d->start;
        od->end_off = d->end;
    }
    lsp_merge_variable_diagnostics(res, copy);
    lsp_merge_unused_results(res);
}

typedef struct {
    const char* text;
    const LspDocInfo* info;
} AnalyzeArg;

// 子プロセス側: パイプラインを 1 回だけ回し、結果を区切りごとに書く。
// 文書の読み込み方（prelude.sp / 標準モジュール / 通常）は lsp_load_document が決める。
// エラーは error.c のキャプチャで診断リストに集められ、parse は文単位、
// typecheck は継続モードで可能な限り先へ進む。打ち切り（上限到達・
// 字句解析エラー・内部エラー）では longjmp でここへ戻り、そこまでに
// 集まった分を返す。codegen は常に行わない
static void analyze_child(const void* arg, int out_fd) {
    const char* text = ((const AnalyzeArg*)arg)->text;
    const LspDocInfo* info = ((const AnalyzeArg*)arg)->info;
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        close(devnull);
    }
    char* copy = strdup(text);
    lsp_sem_begin(copy);
    // longjmp をまたいで使うので volatile にする。打ち切られたときも、
    // それまでに型の付いた AST からシンボル表を作る
    Function* volatile user = NULL;
    Function* volatile whole = NULL;
    if (setjmp(*error_capture_begin()) == 0) {
        Function* loaded = NULL;
        Function* prog = lsp_load_document(copy, info, &loaded);
        user = loaded;
        whole = prog;
        desugar(prog);
        // 定義位置は型検査なしで拾える。型エラーで打ち切られても残る
        lsp_sem_collect_defs(loaded);
        // 融合で消える呼び出しは、型検査前の形のうちに拾う
        lsp_sem_collect_pre(loaded);
        // 型検査で書き換わる前に未定義の読みを集める。
        // 型検査が打ち切られても、集めた分は後段で診断に混ぜる
        lsp_check_variable_diagnostics(loaded, copy, lsp_doc_is_library(info));
        lsp_nav_collect_pre(loaded, copy, info);
        lsp_collect_expression_statements(loaded, copy);
        error_capture_set_continue(true);
        typecheck(prog);
        error_capture_set_continue(false);
        lsp_sem_collect_uses(loaded);
        lsp_judge_expression_statements(prog);
    }
    error_capture_end();
    static CheckResult res;
    build_diagnostics(&res, copy);
    lsp_write_section(out_fd, LSP_SEC_DIAGNOSTICS, &res, sizeof(res));
    long count = 0;
    const LspSemToken* tokens = lsp_sem_finalize(&count);
    lsp_write_section(out_fd, LSP_SEC_TOKENS, tokens, count * (long)sizeof(LspSemToken));
    if (user) {
        lsp_nav_emit(out_fd, user, tokens, count);
        lsp_symbols_emit(out_fd, whole, user, copy, tokens, count);
    }
}

// 解析そのものが失敗したときの診断を 1 件だけ返す。位置は 1 行目全体
// （エディタで下線が見えるように、幅ゼロにはしない）
static void check_failure(CheckResult* res, const char* text, const char* message) {
    memset(res, 0, sizeof(*res));
    res->count = 1;
    OneDiag* d = &res->diags[0];
    d->severity = 1;
    d->start_off = 0;
    long end = 0;
    while (text[end] && text[end] != '\n') {
        end++;
    }
    d->end_off = end;
    snprintf(d->message, sizeof(d->message), "%s", message);
}

static char* copy_bytes(const char* data, long len) {
    char* s = malloc((size_t)len + 1);
    memcpy(s, data, (size_t)len);
    s[len] = '\0';
    return s;
}

static const char* next_section(const char* data, long len, long* off, SectionHeader* h) {
    if (len - *off < (long)sizeof(*h)) return NULL;
    memcpy(h, data + *off, sizeof(*h));
    *off += (long)sizeof(*h);
    if (h->len < 0 || h->len > len - *off) return NULL;
    const char* section = data + *off;
    *off += (long)h->len;
    return section;
}

char* lsp_first_section(const char* data, long len, int tag) {
    long off = 0;
    SectionHeader h;
    const char* section;
    while ((section = next_section(data, len, &off, &h))) {
        if (h.tag == tag) return copy_bytes(section, (long)h.len);
    }
    return NULL;
}

void lsp_analysis_free(LspAnalysis* a) {
    for (long i = 0; i < a->ntexts; i++) {
        free(a->texts[i]);
    }
    free(a->texts);
    free(a->tokens);
    free(a->symbols);
    free(a->diags);
    free(a->occs);
    free(a->defs);
    free(a->hints);
    for (long i = 0; i < a->nlenses; i++) {
        free(a->lenses[i].title);
        free(a->lenses[i].detail);
    }
    free(a->lenses);
    for (long i = 0; i < a->nfiles; i++) {
        free(a->files[i]);
    }
    free(a->files);
    memset(a, 0, sizeof(*a));
}

void lsp_analyze(const char* text, const LspDocInfo* info, CheckResult* diags, LspAnalysis* out) {
    lsp_analysis_free(out);
    out->valid = true;
    AnalyzeArg arg = { text, info };
    LspChildResult child = lsp_run_child(analyze_child, &arg);
    bool have_diags = false;
    long off = 0;
    SectionHeader h;
    const char* data;
    while ((data = next_section(child.data, child.len, &off, &h))) {
        if (h.tag == LSP_SEC_DIAGNOSTICS && h.len == (long)sizeof(*diags)) {
            memcpy(diags, data, sizeof(*diags));
            have_diags = true;
        } else if (h.tag == LSP_SEC_TOKENS && !out->tokens) {
            out->ntokens = (long)h.len / (long)sizeof(LspSemToken);
            out->tokens = (LspSemToken*)copy_bytes(data, (long)h.len);
        } else if (h.tag == LSP_SEC_TEXT) {
            out->texts = realloc(out->texts, sizeof(char*) * (size_t)(out->ntexts + 1));
            out->texts[out->ntexts++] = copy_bytes(data, (long)h.len);
        } else if (h.tag == LSP_SEC_SYMBOLS && !out->symbols) {
            out->nsymbols = (long)h.len / (long)sizeof(LspSymbol);
            out->symbols = (LspSymbol*)copy_bytes(data, (long)h.len);
        } else if (h.tag == LSP_SEC_FILE) {
            out->files = realloc(out->files, sizeof(char*) * (size_t)(out->nfiles + 1));
            out->files[out->nfiles++] = copy_bytes(data, (long)h.len);
        } else if (h.tag == LSP_SEC_DEFS && !out->defs) {
            out->ndefs = (long)h.len / (long)sizeof(LspDef);
            out->defs = (LspDef*)copy_bytes(data, (long)h.len);
        } else if (h.tag == LSP_SEC_OCCS && !out->occs) {
            out->noccs = (long)h.len / (long)sizeof(LspOcc);
            out->occs = (LspOcc*)copy_bytes(data, (long)h.len);
        } else if (h.tag == LSP_SEC_HINTS && !out->hints) {
            out->nhints = (long)h.len / (long)sizeof(LspHint);
            out->hints = (LspHint*)copy_bytes(data, (long)h.len);
        } else if (h.tag == LSP_SEC_LENS && h.len > 2 * (long)sizeof(int64_t)) {
            int64_t range[2];
            memcpy(range, data, sizeof(range));
            char* body = copy_bytes(data + sizeof(range), (long)h.len - (long)sizeof(range));
            size_t title = strlen(body);
            if ((long)(sizeof(range) + title) < (long)h.len) {
                out->lenses = realloc(out->lenses, sizeof(LspLens) * (size_t)(out->nlenses + 1));
                LspLens lens = { (long)range[0], (long)range[1], body, strdup(body + title + 1) };
                out->lenses[out->nlenses++] = lens;
            } else {
                free(body);
            }
        } else if (h.tag == LSP_SEC_APPEND && h.len >= (long)sizeof(int64_t)) {
            // 後から計算した追記（計算量）を、対象のテキストの末尾へつなぐ
            int64_t id;
            memcpy(&id, data, sizeof(id));
            if (id >= 0 && id < out->ntexts) {
                Buf b = {0};
                buf_adds(&b, out->texts[id]);
                buf_addn(&b, data + sizeof(id), (long)h.len - (long)sizeof(id));
                free(out->texts[id]);
                out->texts[id] = b.data;
            }
        }
    }
    free(child.data);
    if (!have_diags) {
        if (child.status == LSP_CHILD_TIMEOUT) {
            char message[256];
            snprintf(message, sizeof(message),
                     "解析が時間切れになりました（%ld ミリ秒）。入れ子が深すぎるなど、コンパイラが終わらない入力です",
                     lsp_child_timeout_ms());
            check_failure(diags, text, message);
        } else if (child.status == LSP_CHILD_ERROR) {
            check_failure(diags, text, "言語サーバーの内部でプロセスを作成できませんでした");
        } else {
            // 子が結果を返す前に落ちた（コンパイラのクラッシュ等）
            check_failure(diags, text, "コンパイラが異常終了しました");
        }
    }
    out->ndiags = diags->count;
    out->diags = malloc(sizeof(OneDiag) * (size_t)(diags->count ? diags->count : 1));
    memcpy(out->diags, diags->diags, sizeof(OneDiag) * (size_t)diags->count);
}
