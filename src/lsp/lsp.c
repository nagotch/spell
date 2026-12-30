// spell の言語サーバー（LSP）。診断（publishDiagnostics）と
// 意味ハイライト（semantic tokens）に対応する。
// stdio で JSON-RPC を話し、didOpen / didChange のたびに全文を
// チェックして診断を push する。
//
// チェックは fork した子プロセスで1回使い切りにする。コンパイラ本体は
// グローバル状態を積み上げる一回限りの設計で、プロセス内に状態を
// 残したまま再チェックすると前回の定義が残ってしまうため。
// 子プロセスでは error.c のキャプチャを有効にし、集まった診断を
// すべてパイプで親へ返す。codegen は実行しない。
#define _POSIX_C_SOURCE 200809L
#include "lsp_diagnostics.h"
#include "lsp_internal.h"
#include <unistd.h>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>

// ===== 最小 JSON パーサ =====
// 必要な値（null / bool / 数値 / 文字列 / 配列 / オブジェクト）だけを
// 木構造へ読み、使い終わったら json_free で解放する

typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } JType;

typedef struct Json Json;
struct Json {
    JType type;
    char* str;    // J_STR
    double num;   // J_NUM
    bool boolean; // J_BOOL
    Json** items; // J_ARR / J_OBJ の値
    char** keys;  // J_OBJ のキー
    int count;
};

typedef struct {
    char* p;
    int depth;
} JParser;

// これより深い入れ子は不正な入力として扱う（再帰でスタックを
// 使い切ってサーバーごと落ちるのを防ぐ）
#define JSON_MAX_DEPTH 100

static Json* json_new(JType type) {
    Json* j = calloc(1, sizeof(Json));
    j->type = type;
    return j;
}

static void json_skip_ws(JParser* ps) {
    while (*ps->p == ' ' || *ps->p == '\t' || *ps->p == '\n' || *ps->p == '\r') {
        ps->p++;
    }
}

static void buf_putc(char** buf, long* len, long* cap, char c) {
    if (*len + 1 >= *cap) {
        *cap = *cap ? *cap * 2 : 32;
        *buf = realloc(*buf, *cap);
    }
    (*buf)[(*len)++] = c;
    (*buf)[*len] = '\0';
}

static void buf_put_utf8(char** buf, long* len, long* cap, long cp) {
    if (cp < 0x80) {
        buf_putc(buf, len, cap, (char)cp);
    } else if (cp < 0x800) {
        buf_putc(buf, len, cap, (char)(0xC0 | (cp >> 6)));
        buf_putc(buf, len, cap, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        buf_putc(buf, len, cap, (char)(0xE0 | (cp >> 12)));
        buf_putc(buf, len, cap, (char)(0x80 | ((cp >> 6) & 0x3F)));
        buf_putc(buf, len, cap, (char)(0x80 | (cp & 0x3F)));
    } else {
        buf_putc(buf, len, cap, (char)(0xF0 | (cp >> 18)));
        buf_putc(buf, len, cap, (char)(0x80 | ((cp >> 12) & 0x3F)));
        buf_putc(buf, len, cap, (char)(0x80 | ((cp >> 6) & 0x3F)));
        buf_putc(buf, len, cap, (char)(0x80 | (cp & 0x3F)));
    }
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// "..." を読み、エスケープを戻した文字列を返す。失敗時は NULL
static char* json_parse_string_raw(JParser* ps) {
    if (*ps->p != '"') {
        return NULL;
    }
    ps->p++;
    char* buf = NULL;
    long len = 0, cap = 0;
    while (*ps->p && *ps->p != '"') {
        char c = *ps->p;
        if (c == '\\') {
            ps->p++;
            char e = *ps->p;
            if (e == '\0') {
                free(buf);
                return NULL;
            }
            ps->p++;
            switch (e) {
                case '"': buf_putc(&buf, &len, &cap, '"'); break;
                case '\\': buf_putc(&buf, &len, &cap, '\\'); break;
                case '/': buf_putc(&buf, &len, &cap, '/'); break;
                case 'b': buf_putc(&buf, &len, &cap, '\b'); break;
                case 'f': buf_putc(&buf, &len, &cap, '\f'); break;
                case 'n': buf_putc(&buf, &len, &cap, '\n'); break;
                case 'r': buf_putc(&buf, &len, &cap, '\r'); break;
                case 't': buf_putc(&buf, &len, &cap, '\t'); break;
                case 'u': {
                    long cp = 0;
                    for (int i = 0; i < 4; i++) {
                        int h = hex_val(ps->p[i]);
                        if (h < 0) {
                            free(buf);
                            return NULL;
                        }
                        cp = cp * 16 + h;
                    }
                    ps->p += 4;
                    // サロゲートペアを1文字へ
                    if (cp >= 0xD800 && cp <= 0xDBFF && ps->p[0] == '\\' && ps->p[1] == 'u') {
                        long lo = 0;
                        bool ok = true;
                        for (int i = 0; i < 4; i++) {
                            int h = hex_val(ps->p[2 + i]);
                            if (h < 0) {
                                ok = false;
                                break;
                            }
                            lo = lo * 16 + h;
                        }
                        if (ok && lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            ps->p += 6;
                        }
                    }
                    buf_put_utf8(&buf, &len, &cap, cp);
                    break;
                }
                default:
                    free(buf);
                    return NULL;
            }
        } else {
            buf_putc(&buf, &len, &cap, c);
            ps->p++;
        }
    }
    if (*ps->p != '"') {
        free(buf);
        return NULL;
    }
    ps->p++;
    if (!buf) {
        buf = calloc(1, 1);
    }
    return buf;
}

static Json* json_parse_value(JParser* ps);
static void json_free(Json* j);

static void json_push(Json* parent, char* key, Json* value) {
    parent->items = realloc(parent->items, sizeof(Json*) * (parent->count + 1));
    if (parent->type == J_OBJ) {
        parent->keys = realloc(parent->keys, sizeof(char*) * (parent->count + 1));
        parent->keys[parent->count] = key;
    }
    parent->items[parent->count] = value;
    parent->count++;
}

static Json* json_parse_value(JParser* ps) {
    json_skip_ws(ps);
    char c = *ps->p;
    if (c == '{' || c == '[') {
        if (++ps->depth > JSON_MAX_DEPTH) {
            return NULL;
        }
        Json* container = json_new(c == '{' ? J_OBJ : J_ARR);
        char close = (c == '{') ? '}' : ']';
        ps->p++;
        json_skip_ws(ps);
        if (*ps->p == close) {
            ps->p++;
            ps->depth--;
            return container;
        }
        while (true) {
            char* key = NULL;
            if (container->type == J_OBJ) {
                json_skip_ws(ps);
                key = json_parse_string_raw(ps);
                if (!key) {
                    json_free(container);
                    return NULL;
                }
                json_skip_ws(ps);
                if (*ps->p != ':') {
                    free(key);
                    json_free(container);
                    return NULL;
                }
                ps->p++;
            }
            Json* value = json_parse_value(ps);
            if (!value) {
                free(key);
                json_free(container);
                return NULL;
            }
            json_push(container, key, value);
            json_skip_ws(ps);
            if (*ps->p == ',') {
                ps->p++;
                continue;
            }
            if (*ps->p == close) {
                ps->p++;
                ps->depth--;
                return container;
            }
            json_free(container);
            return NULL;
        }
    }
    if (c == '"') {
        char* s = json_parse_string_raw(ps);
        if (!s) {
            return NULL;
        }
        Json* j = json_new(J_STR);
        j->str = s;
        return j;
    }
    if (c == 't' && !strncmp(ps->p, "true", 4)) {
        ps->p += 4;
        Json* j = json_new(J_BOOL);
        j->boolean = true;
        return j;
    }
    if (c == 'f' && !strncmp(ps->p, "false", 5)) {
        ps->p += 5;
        return json_new(J_BOOL);
    }
    if (c == 'n' && !strncmp(ps->p, "null", 4)) {
        ps->p += 4;
        return json_new(J_NULL);
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        char* end;
        double v = strtod(ps->p, &end);
        if (end == ps->p) {
            return NULL;
        }
        ps->p = end;
        Json* j = json_new(J_NUM);
        j->num = v;
        return j;
    }
    return NULL;
}

static Json* json_parse(char* text) {
    JParser ps = { text };
    Json* j = json_parse_value(&ps);
    if (!j) {
        return NULL;
    }
    json_skip_ws(&ps);
    if (*ps.p != '\0') {
        json_free(j);
        return NULL;
    }
    return j;
}

static void json_free(Json* j) {
    if (!j) {
        return;
    }
    free(j->str);
    for (int i = 0; i < j->count; i++) {
        json_free(j->items[i]);
        if (j->keys) {
            free(j->keys[i]);
        }
    }
    free(j->items);
    free(j->keys);
    free(j);
}

static Json* json_obj_get(Json* j, const char* key) {
    if (!j || j->type != J_OBJ) {
        return NULL;
    }
    for (int i = 0; i < j->count; i++) {
        if (!strcmp(j->keys[i], key)) {
            return j->items[i];
        }
    }
    return NULL;
}

static Json* json_arr_get(Json* j, int idx) {
    if (!j || j->type != J_ARR || idx < 0 || idx >= j->count) {
        return NULL;
    }
    return j->items[idx];
}

static const char* json_str(Json* j) {
    return (j && j->type == J_STR) ? j->str : NULL;
}

// ===== 送信側の文字列バッファと JSON 生成 =====

// 文字列を JSON の文字列リテラルとして（引用符つきで）追加する。
// 固定長の診断バッファで多バイト文字の途中が切れることなどがあるので、
// 不正な UTF-8 のバイトは U+FFFD にして、送る JSON を常に正しく保つ
static void buf_add_json_string(Buf* b, const char* s) {
    buf_adds(b, "\"");
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        unsigned char c = *p;
        switch (c) {
            case '"': buf_adds(b, "\\\""); break;
            case '\\': buf_adds(b, "\\\\"); break;
            case '\n': buf_adds(b, "\\n"); break;
            case '\r': buf_adds(b, "\\r"); break;
            case '\t': buf_adds(b, "\\t"); break;
            case '\b': buf_adds(b, "\\b"); break;
            case '\f': buf_adds(b, "\\f"); break;
            default:
                if (c < 0x20) {
                    buf_addf(b, "\\u%04x", c);
                } else if (c < 0x80) {
                    buf_addn(b, (const char*)p, 1);
                } else {
                    int n = utf8_seq_len((const char*)p);
                    if (n == 1) {
                        buf_adds(b, "\xEF\xBF\xBD");
                    } else {
                        buf_addn(b, (const char*)p, n);
                        p += n - 1;
                    }
                }
        }
    }
    buf_adds(b, "\"");
}

// リクエストの id をそのまま返すために JSON として書き戻す
static void buf_add_id(Buf* b, Json* id) {
    if (!id) {
        buf_adds(b, "null");
    } else if (id->type == J_NUM) {
        if (id->num == (double)(long)id->num) {
            buf_addf(b, "%ld", (long)id->num);
        } else {
            buf_addf(b, "%g", id->num);
        }
    } else if (id->type == J_STR) {
        buf_add_json_string(b, id->str);
    } else if (id->type == J_BOOL) {
        buf_adds(b, id->boolean ? "true" : "false");
    } else {
        buf_adds(b, "null");
    }
}

// ===== トランスポート（Content-Length フレーミング） =====

typedef struct {
    char buf[8192];
    long len;
    long pos;
} Reader;

static int reader_getc(Reader* r) {
    if (r->pos >= r->len) {
        ssize_t n = read(STDIN_FILENO, r->buf, sizeof(r->buf));
        if (n <= 0) {
            return -1;
        }
        r->len = n;
        r->pos = 0;
    }
    return (unsigned char)r->buf[r->pos++];
}

// 次のメッセージの一部が、すでに読み込み済みか、読めるようになっているか
static bool reader_pending(const Reader* r) {
    if (r->pos < r->len) {
        return true;
    }
    struct pollfd pfd = { STDIN_FILENO, POLLIN, 0 };
    return poll(&pfd, 1, 0) > 0;
}

static bool reader_read_exact(Reader* r, char* out, long n) {
    long got = 0;
    while (got < n) {
        if (r->pos < r->len) {
            long take = r->len - r->pos;
            if (take > n - got) {
                take = n - got;
            }
            memcpy(out + got, r->buf + r->pos, take);
            r->pos += take;
            got += take;
        } else {
            ssize_t m = read(STDIN_FILENO, out + got, n - got);
            if (m <= 0) {
                return false;
            }
            got += m;
        }
    }
    return true;
}

// 1メッセージ分の本体を読み、malloc した文字列で返す。EOF では NULL
static char* read_message(Reader* r) {
    long content_length = -1;
    // ヘッダを空行まで読む
    while (true) {
        char line[1024];
        long n = 0;
        while (true) {
            int c = reader_getc(r);
            if (c < 0) {
                return NULL;
            }
            if (c == '\n') {
                break;
            }
            if (n < (long)sizeof(line) - 1) {
                line[n++] = (char)c;
            }
        }
        if (n > 0 && line[n - 1] == '\r') {
            n--;
        }
        line[n] = '\0';
        if (n == 0) {
            break;
        }
        if (!strncasecmp(line, "Content-Length:", 15)) {
            content_length = strtol(line + 15, NULL, 10);
        }
    }
    // 異常な長さは受け付けない（オーバーフローと巨大な確保の防止）
    if (content_length < 0 || content_length > 64L * 1024 * 1024) {
        return NULL;
    }
    char* body = malloc(content_length + 1);
    if (!body) {
        return NULL;
    }
    if (!reader_read_exact(r, body, content_length)) {
        free(body);
        return NULL;
    }
    body[content_length] = '\0';
    return body;
}

static void write_all(const char* data, long n) {
    long sent = 0;
    while (sent < n) {
        ssize_t m = write(STDOUT_FILENO, data + sent, n - sent);
        if (m <= 0) {
            _exit(1);
        }
        sent += m;
    }
}

static void send_message(const char* body) {
    char header[64];
    int hn = snprintf(header, sizeof(header), "Content-Length: %ld\r\n\r\n", (long)strlen(body));
    write_all(header, hn);
    write_all(body, (long)strlen(body));
}

// ===== 開いているドキュメントの保持 =====

typedef struct {
    char* uri;
    char* text;
    long version;
    bool dirty; // 本文は更新済みだが、診断をまだ送っていない
} Doc;

static Doc* docs;
static int doc_count;
static int doc_cap;

static Doc* find_doc(const char* uri) {
    for (int i = 0; i < doc_count; i++) {
        if (!strcmp(docs[i].uri, uri)) {
            return &docs[i];
        }
    }
    return NULL;
}

static Doc* open_doc(const char* uri, const char* text, long version) {
    Doc* doc = find_doc(uri);
    if (!doc) {
        if (doc_count == doc_cap) {
            doc_cap = doc_cap ? doc_cap * 2 : 8;
            docs = realloc(docs, sizeof(Doc) * doc_cap);
        }
        doc = &docs[doc_count++];
        doc->uri = strdup(uri);
        doc->text = NULL;
        doc->dirty = false;
    }
    free(doc->text);
    doc->text = strdup(text);
    doc->version = version;
    return doc;
}

static void close_doc(const char* uri) {
    for (int i = 0; i < doc_count; i++) {
        if (!strcmp(docs[i].uri, uri)) {
            free(docs[i].uri);
            free(docs[i].text);
            docs[i] = docs[--doc_count];
            return;
        }
    }
}

// ===== チェック（fork した子プロセスでコンパイラを回す） =====

// 子プロセス側: パイプラインを回し、結果をパイプへ書いて _exit する
// 文書の読み込み方（prelude.sp / 標準モジュール / 通常）は lsp_load_document が決める。
// エラーは error.c のキャプチャで診断リストに集められ、parse は文単位、
// typecheck は継続モードで可能な限り先へ進む。打ち切り（上限到達・
// 字句解析エラー・内部エラー）では longjmp でここへ戻り、そこまでに
// 集まった診断を返す。codegen は常に行わない
typedef struct {
    const char* text;
    const LspDocInfo* info;
} CheckArg;

static void run_check_child(const void* arg, int out_fd) {
    const char* text = ((const CheckArg*)arg)->text;
    const LspDocInfo* info = ((const CheckArg*)arg)->info;
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
    }
    CheckResult res;
    memset(&res, 0, sizeof(res));
    char* copy = strdup(text);
    if (setjmp(*error_capture_begin()) == 0) {
        Function* user_prog = NULL;
        Function* prog = lsp_load_document(copy, info, &user_prog);
        // 型検査で書き換わる前に未定義の読みを集める。
        // 型検査が打ち切られても、集めた分は後段で診断に混ぜる
        desugar(prog);
        lsp_check_variable_diagnostics(user_prog, copy, lsp_doc_is_library(info));
        error_capture_set_continue(true);
        typecheck(prog);
        error_capture_set_continue(false);
    }
    error_capture_end();
    // 集まった診断を、位置＋メッセージで重複を取り除いて結果へ移す
    for (int i = 0; i < error_diag_count; i++) {
        ErrorDiag* d = &error_diags[i];
        OneDiag od;
        memset(&od, 0, sizeof(od));
        od.severity = 1;
        // 同じ大きさの終端済みバッファなので丸ごと写す
        _Static_assert(sizeof(od.message) == sizeof(d->message), "diagnostic message size");
        memcpy(od.message, d->message, sizeof(od.message));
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
        for (int j = 0; j < res.count; j++) {
            OneDiag* e = &res.diags[j];
            if (e->start_off == od.start_off && e->end_off == od.end_off
                    && !strcmp(e->message, od.message)) {
                dup = true;
                break;
            }
        }
        if (!dup && res.count < ERROR_DIAG_MAX) {
            res.diags[res.count++] = od;
        }
    }
    for (int i = 0; i < warning_diag_count && res.count < ERROR_DIAG_MAX; i++) {
        const ErrorDiag* d = &warning_diags[i];
        if (d->src != copy) {
            continue;
        }
        OneDiag* od = &res.diags[res.count++];
        od->severity = 2;
        memcpy(od->message, d->message, sizeof(od->message));
        od->start_off = d->start;
        od->end_off = d->end;
    }
    lsp_merge_variable_diagnostics(&res, copy);
    const char* p = (const char*)&res;
    long left = (long)sizeof(res);
    while (left > 0) {
        ssize_t n = write(out_fd, p, left);
        if (n <= 0) {
            break;
        }
        p += n;
        left -= n;
    }
}

// 解析そのものが失敗したときの診断を 1 件だけ返す。位置は 1 行目全体
// （エディタで下線が見えるように、幅ゼロにはしない）
static CheckResult check_failure(const char* text, const char* message) {
    CheckResult res;
    memset(&res, 0, sizeof(res));
    res.count = 1;
    OneDiag* d = &res.diags[0];
    d->severity = 1;
    d->start_off = 0;
    long end = 0;
    while (text[end] && text[end] != '\n') {
        end++;
    }
    d->end_off = end;
    snprintf(d->message, sizeof(d->message), "%s", message);
    return res;
}

static CheckResult run_check(const char* text, const LspDocInfo* info) {
    CheckArg arg = { text, info };
    LspChildResult child = lsp_run_child(run_check_child, &arg);
    CheckResult res;
    if (child.status == LSP_CHILD_OK && child.len == (long)sizeof(res)) {
        memcpy(&res, child.data, sizeof(res));
    } else if (child.status == LSP_CHILD_TIMEOUT) {
        char message[256];
        snprintf(message, sizeof(message),
                 "解析が時間切れになりました（%ld ミリ秒）。入れ子が深すぎるなど、コンパイラが終わらない入力です",
                 lsp_child_timeout_ms());
        res = check_failure(text, message);
    } else if (child.status == LSP_CHILD_ERROR) {
        res = check_failure(text, "言語サーバーの内部でプロセスを作成できませんでした");
    } else {
        // 子が結果を返す前に落ちた（コンパイラのクラッシュ等）
        res = check_failure(text, "コンパイラが異常終了しました");
    }
    free(child.data);
    return res;
}

// ===== 診断の送信 =====

// initialize で交渉した結果: true なら列は UTF-8（バイト）
// 単位、false なら LSP 標準の UTF-16 単位
static bool client_prefers_utf8;

static void publish_diagnostics(const Doc* doc) {
    LspDocInfo info = {0};
    lsp_doc_info(doc->uri, &info);
    CheckResult r = run_check(doc->text, &info);
    Buf b = {0};
    buf_adds(&b, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":");
    buf_add_json_string(&b, doc->uri);
    buf_addf(&b, ",\"version\":%ld,\"diagnostics\":[", doc->version);
    for (int i = 0; i < r.count; i++) {
        OneDiag* d = &r.diags[i];
        if (i > 0) {
            buf_adds(&b, ",");
        }
        // 範囲を、交渉したエンコーディング（UTF-8 / UTF-16）の列へ変換する
        long start_line, start_char, end_line, end_char;
        lsp_offset_to_pos(doc->text, d->start_off, client_prefers_utf8, &start_line, &start_char);
        lsp_offset_to_pos(doc->text, d->end_off, client_prefers_utf8, &end_line, &end_char);
        buf_addf(&b, "{\"range\":{\"start\":{\"line\":%ld,\"character\":%ld},\"end\":{\"line\":%ld,\"character\":%ld}},\"severity\":%d,\"source\":\"spell\",\"message\":",
                 start_line, start_char, end_line, end_char,
                 d->severity ? d->severity : 1);
        buf_add_json_string(&b, d->message);
        buf_adds(&b, "}");
    }
    buf_adds(&b, "]}}");
    send_message(b.data);
    free(b.data);
}

static void publish_empty_diagnostics(const char* uri) {
    Buf b = {0};
    buf_adds(&b, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":");
    buf_add_json_string(&b, uri);
    buf_adds(&b, ",\"diagnostics\":[]}}");
    send_message(b.data);
    free(b.data);
}

// 編集で溜まった診断を送る。同じ文書への連続した編集は本文だけを更新して
// おき、ここで最新の版を 1 回だけ解析する
static void flush_dirty_docs(void) {
    for (int i = 0; i < doc_count; i++) {
        if (docs[i].dirty) {
            docs[i].dirty = false;
            publish_diagnostics(&docs[i]);
        }
    }
}

static void respond_result(Json* id, const char* result_json) {
    Buf b = {0};
    buf_adds(&b, "{\"jsonrpc\":\"2.0\",\"id\":");
    buf_add_id(&b, id);
    buf_adds(&b, ",\"result\":");
    buf_adds(&b, result_json);
    buf_adds(&b, "}");
    send_message(b.data);
    free(b.data);
}

static void respond_error(Json* id, long code, const char* message) {
    Buf b = {0};
    buf_adds(&b, "{\"jsonrpc\":\"2.0\",\"id\":");
    buf_add_id(&b, id);
    buf_addf(&b, ",\"error\":{\"code\":%ld,\"message\":", code);
    buf_add_json_string(&b, message);
    buf_adds(&b, "}}");
    send_message(b.data);
    free(b.data);
}

// ===== メインループ =====

int main(void) {
    Reader reader = {0};
    bool shutdown = false;
    char* body;
    while (true) {
        // 続きのメッセージがすでに届いていなければ、今ある編集を解析して送る。
        // 届いていれば先に読み、同じ文書への編集は最新の版だけを解析する
        if (!reader_pending(&reader)) {
            flush_dirty_docs();
        }
        body = read_message(&reader);
        if (body == NULL) {
            break;
        }
        Json* msg = json_parse(body);
        free(body);
        if (!msg) {
            continue;
        }
        Json* id = json_obj_get(msg, "id");
        const char* method = json_str(json_obj_get(msg, "method"));
        if (!method) {
            json_free(msg);
            continue;
        }
        // 編集の連続（didOpen / didChange）以外のメッセージの前には、
        // 溜まっていた診断を送って順序を保つ
        if (strcmp(method, "textDocument/didOpen") && strcmp(method, "textDocument/didChange")) {
            flush_dirty_docs();
        }
        if (!strcmp(method, "initialize")) {
            // positionEncodings の交渉: クライアントの提示順（優先順）
            // で、サーバーが対応する最初のものを選ぶ。対応は utf-16 と
            // utf-8 で、どちらも無ければ LSP 標準の UTF-16 単位にする
            Json* params = json_obj_get(msg, "params");
            Json* caps = json_obj_get(params, "capabilities");
            Json* general = json_obj_get(caps, "general");
            Json* encs = json_obj_get(general, "positionEncodings");
            bool utf8 = false;
            bool decided = false;
            if (encs && encs->type == J_ARR) {
                for (int i = 0; i < encs->count && !decided; i++) {
                    const char* e = json_str(encs->items[i]);
                    if (e && !strcmp(e, "utf-8")) {
                        utf8 = true;
                        decided = true;
                    } else if (e && !strcmp(e, "utf-16")) {
                        decided = true;
                    }
                }
            }
            client_prefers_utf8 = utf8;
            Buf b = {0};
            buf_adds(&b, "{\"capabilities\":{\"textDocumentSync\":1,\"hoverProvider\":true,");
            buf_adds(&b, lsp_semantic_tokens_capability);
            if (utf8) {
                buf_adds(&b, ",\"positionEncoding\":\"utf-8\"");
            }
            buf_adds(&b, "},\"serverInfo\":{\"name\":\"spell-lsp\",\"version\":\"0.1.0\"}}");
            respond_result(id, b.data);
            free(b.data);
        } else if (!strcmp(method, "textDocument/hover")) {
            if (id) {
                Json* params = json_obj_get(msg, "params");
                const char* uri = json_str(json_obj_get(json_obj_get(params, "textDocument"), "uri"));
                Json* position = json_obj_get(params, "position");
                Json* line = json_obj_get(position, "line");
                Json* column = json_obj_get(position, "character");
                const Doc* doc = uri ? find_doc(uri) : NULL;
                bool valid_position = doc && line && column
                    && line->type == J_NUM && column->type == J_NUM
                    && line->num >= 0 && column->num >= 0
                    && line->num <= strlen(doc->text) && column->num <= strlen(doc->text);
                LspDocInfo info = {0};
                if (doc) lsp_doc_info(doc->uri, &info);
                char* hover = valid_position ? lsp_hover(doc->text,
                    (long)line->num, (long)column->num, client_prefers_utf8,
                    &info) : NULL;
                if (hover) {
                    Buf b = {0};
                    buf_adds(&b, "{\"contents\":{\"kind\":\"plaintext\",\"value\":");
                    buf_add_json_string(&b, hover);
                    buf_adds(&b, "}}");
                    respond_result(id, b.data);
                    free(b.data);
                } else respond_result(id, "null");
                free(hover);
            }
        } else if (!strcmp(method, "textDocument/semanticTokens/full")) {
            if (id) {
                Json* params = json_obj_get(msg, "params");
                Json* td = json_obj_get(params, "textDocument");
                const char* uri = json_str(json_obj_get(td, "uri"));
                const Doc* doc = uri ? find_doc(uri) : NULL;
                LspDocInfo info = {0};
                if (doc) lsp_doc_info(doc->uri, &info);
                char* result = lsp_semantic_tokens_result(doc ? doc->text : NULL, &info,
                                                          client_prefers_utf8);
                respond_result(id, result);
                free(result);
            }
        } else if (!strcmp(method, "shutdown")) {
            shutdown = true;
            respond_result(id, "null");
        } else if (!strcmp(method, "exit")) {
            json_free(msg);
            return shutdown ? 0 : 1;
        } else if (!strcmp(method, "textDocument/didOpen")) {
            Json* params = json_obj_get(msg, "params");
            Json* td = json_obj_get(params, "textDocument");
            const char* uri = json_str(json_obj_get(td, "uri"));
            const char* text = json_str(json_obj_get(td, "text"));
            Json* version = json_obj_get(td, "version");
            if (uri && text) {
                Doc* doc = open_doc(uri, text, version ? (long)version->num : 0);
                doc->dirty = true;
            }
        } else if (!strcmp(method, "textDocument/didChange")) {
            Json* params = json_obj_get(msg, "params");
            Json* td = json_obj_get(params, "textDocument");
            const char* uri = json_str(json_obj_get(td, "uri"));
            Json* version = json_obj_get(td, "version");
            Json* changes = json_obj_get(params, "contentChanges");
            // 全文同期（textDocumentSync: 1）なので、最後の要素が最新の本文
            Json* last = (changes && changes->type == J_ARR)
                ? json_arr_get(changes, changes->count - 1) : NULL;
            const char* text = json_str(json_obj_get(last, "text"));
            if (uri && text) {
                Doc* doc = open_doc(uri, text, version ? (long)version->num : 0);
                doc->dirty = true;
            }
        } else if (!strcmp(method, "textDocument/didClose")) {
            Json* params = json_obj_get(msg, "params");
            Json* td = json_obj_get(params, "textDocument");
            const char* uri = json_str(json_obj_get(td, "uri"));
            if (uri) {
                // 溜まっていた診断は上で送り済み。閉じる文書の分も空にして送る
                publish_empty_diagnostics(uri);
                close_doc(uri);
            }
        } else if (id) {
            respond_error(id, -32601, "対応していないメソッドです");
        }
        json_free(msg);
    }
    // 入力が閉じられた。溜まっていた診断は、読み切ったあとでも送る
    flush_dirty_docs();
    return 0;
}
