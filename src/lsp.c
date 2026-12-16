// spell の言語サーバー（LSP）。診断（publishDiagnostics）と
// 意味ハイライト（semantic tokens、step 141）に対応する。
// stdio で JSON-RPC を話し、didOpen / didChange のたびに全文を
// チェックして診断を push する。
//
// チェックは fork した子プロセスで1回使い切りにする。コンパイラ本体は
// グローバル状態を積み上げる一回限りの設計で、プロセス内に状態を
// 残したまま再チェックすると前回の定義が残ってしまうため。
// 子プロセスでは error.c のキャプチャを有効にし、集まった診断を
// すべてパイプで親へ返す。codegen は実行しない。
#define _POSIX_C_SOURCE 200809L
#include "spell.h"
#include <unistd.h>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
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

typedef struct {
    char* data;
    long len;
    long cap;
} Buf;

static void buf_addn(Buf* b, const char* s, long n) {
    if (b->len + n + 1 > b->cap) {
        long cap = b->cap ? b->cap : 256;
        while (b->len + n + 1 > cap) {
            cap *= 2;
        }
        b->cap = cap;
        b->data = realloc(b->data, cap);
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void buf_adds(Buf* b, const char* s) {
    buf_addn(b, s, (long)strlen(s));
}

static void buf_addf(Buf* b, const char* fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    buf_adds(b, tmp);
}

// 文字列を JSON の文字列リテラルとして（引用符つきで）追加する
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
                } else {
                    buf_addn(b, (const char*)p, 1);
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

typedef struct {
    long start_line;
    long start_char;
    long end_line;
    long end_char;
    int severity; // 1 = Error、2 = Warning（step 148）。0 は未設定で Error 扱い
    char message[4096];
} OneDiag;

typedef struct {
    int count;
    OneDiag diags[ERROR_DIAG_MAX];
} CheckResult;

// バイトオフセットを行・列（0始まり、列は文字＝コードポイント単位）へ
static void offset_to_pos(const char* text, long off, long* line, long* ch) {
    long l = 0;
    long c = 0;
    for (long i = 0; i < off && text[i]; i++) {
        if (text[i] == '\n') {
            l++;
            c = 0;
        } else if (((unsigned char)text[i] & 0xC0) != 0x80) {
            c++;
        }
    }
    *line = l;
    *ch = c;
}

static long utf8_len_at(const char* text, long off) {
    unsigned char c = (unsigned char)text[off];
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

// 未定義変数の検出（step 144）: 実装は意味ハイライトの節の後ろにある。
// 診断の子プロセスでのみ使い、コンパイラ本体の挙動は変えない
static void undef_analyze(Function* user_prog, const char* text);
static void undef_merge(CheckResult* res, const char* text);
// 未使用変数の警告（step 148）: 実装は undef と同じ節にある
static void unused_merge(CheckResult* res, const char* text);
// 文書が prelude.sp 自身かどうか（step 153）。prelude の公開グローバル
// （DIR4 / DIR8 など）は利用者のプログラムから使われるための API で、
// prelude 内で使われないのが正常なので、prelude 自身を開いたときは
// グローバルの未使用警告を出さない。run_check_child が解析前に立てる
static bool unused_doc_is_prelude;

// 子プロセス側: パイプラインを回し、結果をパイプへ書いて _exit する
// is_prelude のときは組み込み prelude を読み込まず、本文だけで回す。
// エラーは error.c のキャプチャで診断リストに集められ、parse は文単位、
// typecheck は継続モードで可能な限り先へ進む。打ち切り（上限到達・
// 字句解析エラー・内部エラー）では longjmp でここへ戻り、そこまでに
// 集まった診断を返す。codegen は常に行わない
static void run_check_child(const char* text, int out_fd, int is_prelude) {
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
    }
    CheckResult res;
    memset(&res, 0, sizeof(res));
    char* copy = strdup(text);
    if (setjmp(*error_capture_begin()) == 0) {
        Function* prog = NULL;
        if (!is_prelude) {
            char prelude_path[4096];
            spell_prelude_path(prelude_path, sizeof(prelude_path));
            prog = load_program_prelude(prelude_path);
        }
        Function* user_prog = load_program_text(copy, (char*)"spell-lsp");
        if (prog) {
            Function* tail = prog;
            while (tail->next) {
                tail = tail->next;
            }
            tail->next = user_prog;
        } else {
            prog = user_prog;
        }
        // 未定義変数の検出（step 144）: desugar / 型検査で書き換わる
        // 前のパース直後の木で集める。型検査が打ち切られても、集めた
        // 分は後段の undef_merge で診断に混ぜる
        unused_doc_is_prelude = is_prelude != 0;
        undef_analyze(user_prog, copy);
        error_capture_set_continue(true);
        desugar(prog);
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
        snprintf(od.message, sizeof(od.message), "%s", d->message);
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
                eo = so + (so < text_len ? utf8_len_at(copy, so) : 0);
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
                offset_to_pos(copy, end_off, &od.end_line, &od.end_char);
                od.start_line = od.end_line;
                od.start_char = od.end_char;
                if (end_off > 0 && copy[end_off - 1] != '\n') {
                    long prev = end_off - 1;
                    while (prev > 0 && ((unsigned char)copy[prev] & 0xC0) == 0x80) {
                        prev--;
                    }
                    offset_to_pos(copy, prev, &od.start_line, &od.start_char);
                }
            } else {
                offset_to_pos(copy, so, &od.start_line, &od.start_char);
                offset_to_pos(copy, eo, &od.end_line, &od.end_char);
            }
        }
        bool dup = false;
        for (int j = 0; j < res.count; j++) {
            OneDiag* e = &res.diags[j];
            if (e->start_line == od.start_line && e->start_char == od.start_char
                    && e->end_line == od.end_line && e->end_char == od.end_char
                    && !strcmp(e->message, od.message)) {
                dup = true;
                break;
            }
        }
        if (!dup && res.count < ERROR_DIAG_MAX) {
            res.diags[res.count++] = od;
        }
    }
    // 未定義変数の検出（step 144）: 型検査（step 79）が同じ位置に
    // 既に出している分は除き、漏れている分だけを追加する
    undef_merge(&res, copy);
    // 未使用変数の警告（step 148）: undef_analyze が集めた束縛のうち、
    // 読みが一度も無いものを severity Warning で追加する
    unused_merge(&res, copy);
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
    _exit(0);
}

static CheckResult run_check(const char* text, int is_prelude) {
    CheckResult res;
    memset(&res, 0, sizeof(res));
    int fds[2];
    if (pipe(fds) < 0) {
        res.count = 1;
        snprintf(res.diags[0].message, sizeof(res.diags[0].message), "言語サーバーの内部でパイプを作成できませんでした");
        return res;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        res.count = 1;
        snprintf(res.diags[0].message, sizeof(res.diags[0].message), "言語サーバーの内部でプロセスを作成できませんでした");
        return res;
    }
    if (pid == 0) {
        close(fds[0]);
        run_check_child(text, fds[1], is_prelude);
    }
    close(fds[1]);
    char* p = (char*)&res;
    long got = 0;
    while (got < (long)sizeof(res)) {
        ssize_t n = read(fds[0], p + got, (long)sizeof(res) - got);
        if (n <= 0) {
            break;
        }
        got += n;
    }
    close(fds[0]);
    int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        // シグナルで中断されたら待ち直す
    }
    if (got < (long)sizeof(res)) {
        // 子が結果を返す前に落ちた（コンパイラのクラッシュ等）
        memset(&res, 0, sizeof(res));
        res.count = 1;
        snprintf(res.diags[0].message, sizeof(res.diags[0].message), "コンパイラが異常終了しました");
    }
    return res;
}

// ===== 診断の送信 =====

// prelude.sp 自身を開いたときは、組み込み prelude と二重定義になるのを避け、
// 本文だけでチェックする（prelude は自己完結しているので意味論もその方が正しい）。
// 別ディレクトリの同名ファイルも対象になるが、実用上の問題はないと判断した
static int uri_is_prelude(const char* uri) {
    const char* suffix = "/prelude.sp";
    size_t ulen = strlen(uri);
    size_t slen = strlen(suffix);
    return ulen >= slen && !strcmp(uri + ulen - slen, suffix);
}

static void publish_diagnostics(const Doc* doc) {
    CheckResult r = run_check(doc->text, uri_is_prelude(doc->uri));
    Buf b = {0};
    buf_adds(&b, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":");
    buf_add_json_string(&b, doc->uri);
    buf_addf(&b, ",\"version\":%ld,\"diagnostics\":[", doc->version);
    for (int i = 0; i < r.count; i++) {
        OneDiag* d = &r.diags[i];
        if (i > 0) {
            buf_adds(&b, ",");
        }
        buf_addf(&b, "{\"range\":{\"start\":{\"line\":%ld,\"character\":%ld},\"end\":{\"line\":%ld,\"character\":%ld}},\"severity\":%d,\"source\":\"spell\",\"message\":",
                 d->start_line, d->start_char, d->end_line, d->end_char,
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

// ===== 意味ハイライト（step 141: semantic tokens） =====
//
// 対応表（先輩決定）: クラス名（定義・使用）→ class、組み込み型と
// 注釈位置の型名 → type、関数 → function、メソッド → method、
// 引数 → parameter、ローカル変数 → variable、フィールド → property、
// self → variable + 修飾子 selfRef、コメント → comment。
// キーワード・文字列・数値・演算子は対象外（従来の構文ハイライト）。
//
// 収集は診断と同じく fork した子プロセスで行う。定義位置はトークン
// 列だけから（型検査なしで）拾い、使用位置は型検査後の AST から
// 解決できた識別子だけを拾う。途中で打ち切られても、集まった分
// （最低でもコメントと定義位置）はそのまま返す。

enum {
    ST_CLASS = 0,
    ST_TYPE,
    ST_FUNCTION,
    ST_METHOD,
    ST_PARAMETER,
    ST_VARIABLE,
    ST_PROPERTY,
    ST_COMMENT
};

enum {
    SM_DECLARATION = 1,
    SM_SELFREF = 2
};

typedef struct {
    long offset; // ユーザー文書内のバイトオフセット
    long len;    // バイト長
    int type;    // ST_*
    int mods;    // SM_* のビット
} SemRaw;

static SemRaw* sem_raws;
static long sem_raw_count;
static long sem_raw_cap;
static const char* sem_src; // ユーザー文書のテキスト（子側の copy）
static long sem_src_len;

static void sem_emit(long offset, long len, int type, int mods) {
    if (offset < 0 || len <= 0 || offset + len > sem_src_len) {
        return;
    }
    if (sem_raw_count == sem_raw_cap) {
        sem_raw_cap = sem_raw_cap ? sem_raw_cap * 2 : 512;
        sem_raws = realloc(sem_raws, sem_raw_cap * sizeof(SemRaw));
    }
    sem_raws[sem_raw_count].offset = offset;
    sem_raws[sem_raw_count].len = len;
    sem_raws[sem_raw_count].type = type;
    sem_raws[sem_raw_count].mods = mods;
    sem_raw_count++;
}

static bool sem_ptr_in_user(const char* p) {
    // 別アロケーション由来のポインタ同士の関係演算は C 標準では
    // 未定義動作のため、uintptr_t へ変換してから比較する
    uintptr_t u = (uintptr_t)p;
    uintptr_t lo = (uintptr_t)sem_src;
    return u >= lo && u < lo + (uintptr_t)sem_src_len;
}

// 識別子トークンなら、その位置へ出す。prelude 側のトークンや合成
// トークンは文書の範囲外なので、ここで落ちる
static void sem_emit_tok(Token* tok, int type, int mods) {
    if (!tok || tok->kind != TK_IDENT || !sem_ptr_in_user(tok->str)) {
        return;
    }
    sem_emit((long)((uintptr_t)tok->str - (uintptr_t)sem_src), tok->len, type, mods);
}

static bool sem_name_is(const char* s, long len, const char* lit) {
    return (long)strlen(lit) == len && !memcmp(s, lit, (size_t)len);
}

// トークンの文字列がノードの名前と一致するか。型検査が合成した
// ノード（名前は文字列リテラル、トークンは演算子等）は一致しない
// ため、使用位置の誤検出を防げる
static bool sem_tok_matches(Token* tok, const char* name, int len) {
    return tok && tok->kind == TK_IDENT && tok->len == len && name
            && !memcmp(tok->str, name, (size_t)len);
}

static bool sem_tok_is_sym(Token* t, const char* sym) {
    long len = (long)strlen(sym);
    return t && t->kind == TK_SYMBOL && t->len == len && !memcmp(t->str, sym, (size_t)len);
}

// ---- コメントの収集 ----
// コメントはトークン列に残らない（字句解析が読み飛ばす）ため、
// 本文テキストを直接走査して拾う。文字列の中の `#` は拾わない

static bool sem_is_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
            || (c >= '0' && c <= '9') || c == '_';
}

// 文字列リテラル（i は引用符の位置）を読み飛ばし、閉じ引用符の直後を返す
static long sem_skip_string(const char* text, long i, long n) {
    char quote = text[i];
    i++;
    while (i < n && text[i] != quote && text[i] != '\n') {
        if (text[i] == '\\' && i + 1 < n) {
            i++;
        }
        i++;
    }
    return i < n ? i + 1 : n;
}

// f-string（i は `f` の位置）を読み飛ばし、閉じ引用符の直後を返す。
// 字句解析（scan_fstr_literal）と同じ境界で読む: 波括弧のエスケープと、
// 式部の中の文字列・入れ子 f-string を数える
static long sem_skip_fstring(const char* text, long i, long n, int depth) {
    char quote = text[i + 1];
    i += 2;
    while (i < n && text[i] != quote) {
        char c = text[i];
        if (c == '\\' && i + 1 < n) {
            i += 2;
            continue;
        }
        if (c == '{') {
            if (i + 1 < n && text[i + 1] == '{') {
                i += 2;
                continue;
            }
            i++;
            int brace = 1;
            while (i < n && brace > 0) {
                char d = text[i];
                if (d == '"' || d == '\'') {
                    i = sem_skip_string(text, i, n);
                    continue;
                }
                if (d == 'f' && i + 1 < n && (text[i + 1] == '"' || text[i + 1] == '\'')
                        && i > 0 && !sem_is_ident_char(text[i - 1]) && depth < 8) {
                    i = sem_skip_fstring(text, i, n, depth + 1);
                    continue;
                }
                if (d == '{') {
                    brace++;
                } else if (d == '}') {
                    brace--;
                }
                i++;
            }
            continue;
        }
        if (c == '}' && i + 1 < n && text[i + 1] == '}') {
            i += 2;
            continue;
        }
        i++;
    }
    return i < n ? i + 1 : n;
}

static void sem_scan_comments(const char* text, long n) {
    long i = 0;
    while (i < n) {
        char c = text[i];
        if (c == '"' || c == '\'') {
            i = sem_skip_string(text, i, n);
            continue;
        }
        if (c == 'f' && i + 1 < n && (text[i + 1] == '"' || text[i + 1] == '\'')
                && (i == 0 || !sem_is_ident_char(text[i - 1]))) {
            i = sem_skip_fstring(text, i, n, 0);
            continue;
        }
        if (c == '#') {
            long j = i;
            while (j < n && text[j] != '\n') {
                j++;
            }
            sem_emit(i, j - i, ST_COMMENT, 0);
            i = j;
            continue;
        }
        if (c == '/' && i + 1 < n && text[i + 1] == '*') {
            long j = i + 2;
            while (j + 1 < n && !(text[j] == '*' && text[j + 1] == '/')) {
                j++;
            }
            long end = (j + 1 < n) ? j + 2 : n;
            // 意味トークンは1行に収まる必要があるため、複数行に
            // わたる場合は行ごとに分割して出す
            long seg = i;
            for (long k = i; k < end; k++) {
                if (text[k] == '\n') {
                    if (k > seg) {
                        sem_emit(seg, k - seg, ST_COMMENT, 0);
                    }
                    seg = k + 1;
                }
            }
            if (end > seg) {
                sem_emit(seg, end - seg, ST_COMMENT, 0);
            }
            i = end;
            continue;
        }
        i++;
    }
}

// ---- 型注釈のトークン走査 ----

// 注釈位置の識別子の分類: 組み込み型名と型引数は type、クラス名は
// class、それ以外（未定義の型名等）も type に寄せる
static int sem_classify_type_ident(Token* tok, Class* klass_ctx) {
    static const char* builtins[] = { "int", "bool", "str", "inf", "char", "array" };
    for (int i = 0; i < 6; i++) {
        if (sem_name_is(tok->str, tok->len, builtins[i])) {
            return ST_TYPE;
        }
    }
    if (klass_ctx) {
        for (int i = 0; i < klass_ctx->tparam_count; i++) {
            if (klass_ctx->tparam_lens[i] == tok->len
                    && !memcmp(klass_ctx->tparams[i], tok->str, (size_t)tok->len)) {
                return ST_TYPE;
            }
        }
    }
    if (find_class(tok->str, tok->len)) {
        return ST_CLASS;
    }
    return ST_TYPE;
}

// 型式のトークン列を歩き、識別子を分類して出す。型式の範囲を超えた
// トークン（引数区切り・代入の `=`・本体の `{`・呼び出しの `(` 等）で
// 止まり、そのトークンを返す。原子の直後に来た識別子は型式の続き
// ではないので、そこで終わる（次のフィールド名等を飲み込まないため）
static Token* sem_walk_type_span(Token* t, Class* klass_ctx) {
    int angle = 0, paren = 0, brack = 0;
    bool need_atom = true;
    while (t) {
        if (t->kind == TK_IDENT) {
            if (!need_atom) {
                break;
            }
            sem_emit_tok(t, sem_classify_type_ident(t, klass_ctx), 0);
            need_atom = false;
            t = t->next;
            continue;
        }
        if (t->kind == TK_KEYWORD && t->keyword == KW_FN) {
            need_atom = true;
            t = t->next;
            continue;
        }
        if (t->kind != TK_SYMBOL) {
            break;
        }
        char c0 = t->str[0];
        if (t->len == 1) {
            if (c0 == '[') {
                brack++;
                need_atom = true;
                t = t->next;
                continue;
            }
            if (c0 == ']') {
                if (brack == 0) break;
                brack--;
                need_atom = false;
                t = t->next;
                continue;
            }
            if (c0 == '(') {
                if (!need_atom && paren == 0) break;
                paren++;
                need_atom = true;
                t = t->next;
                continue;
            }
            if (c0 == ')') {
                if (paren == 0) break;
                paren--;
                need_atom = false;
                t = t->next;
                continue;
            }
            if (c0 == ',') {
                if (angle == 0 && paren == 0 && brack == 0) break;
                need_atom = true;
                t = t->next;
                continue;
            }
            if (c0 == '<') {
                angle++;
                need_atom = true;
                t = t->next;
                continue;
            }
            if (c0 == '>') {
                angle--;
                if (angle < 0) break;
                need_atom = false;
                t = t->next;
                continue;
            }
            break;
        }
        if (sem_tok_is_sym(t, "->")) {
            need_atom = true;
            t = t->next;
            continue;
        }
        if (c0 == '>') {
            // `>>` 等は閉じ括弧の連続として数える
            angle -= t->len;
            if (angle < 0) break;
            need_atom = false;
            t = t->next;
            continue;
        }
        break;
    }
    return t;
}

// ---- 定義位置の走査 ----

// 捕捉変数の分類用に、関数の仮引数名を控える（上限6個は Function と同じ）
typedef struct {
    Function* func;
    int count;
    const char* names[6];
    long lens[6];
} SemParams;

static SemParams* sem_params_list;
static long sem_params_count;
static long sem_params_cap;

static SemParams* sem_params_for(Function* f) {
    for (long i = 0; i < sem_params_count; i++) {
        if (sem_params_list[i].func == f) {
            return &sem_params_list[i];
        }
    }
    if (sem_params_count == sem_params_cap) {
        sem_params_cap = sem_params_cap ? sem_params_cap * 2 : 64;
        sem_params_list = realloc(sem_params_list, sem_params_cap * sizeof(SemParams));
    }
    SemParams* sp = &sem_params_list[sem_params_count++];
    memset(sp, 0, sizeof(*sp));
    sp->func = f;
    return sp;
}

static SemParams* sem_params_find(Function* f) {
    for (long i = 0; i < sem_params_count; i++) {
        if (sem_params_list[i].func == f) {
            return &sem_params_list[i];
        }
    }
    return NULL;
}

static void sem_record_param(SemParams* sp, Token* tok) {
    if (sp && sp->count < 6) {
        sp->names[sp->count] = tok->str;
        sp->lens[sp->count] = tok->len;
        sp->count++;
    }
}

// `(` のトークンから引数リストを歩く: 引数名（メソッドの先頭は
// self）と、コロンの後の型注釈を出す。`)` の次のトークンを返す
static Token* sem_walk_params(Token* lparen, Class* klass_ctx, bool is_method, SemParams* rec) {
    Token* t = lparen->next;
    int depth = 1;
    int idx = 0;
    bool seg_named = false;
    bool seg_colon = false;
    while (t && depth > 0) {
        if (sem_tok_is_sym(t, "(")) {
            depth++;
            t = t->next;
            continue;
        }
        if (sem_tok_is_sym(t, ")")) {
            depth--;
            t = t->next;
            continue;
        }
        if (depth != 1) {
            t = t->next;
            continue;
        }
        if (sem_tok_is_sym(t, ",")) {
            idx++;
            seg_named = false;
            seg_colon = false;
            t = t->next;
            continue;
        }
        if (seg_colon) {
            t = sem_walk_type_span(t, klass_ctx);
            seg_colon = false;
            continue;
        }
        if (sem_tok_is_sym(t, ":")) {
            seg_colon = true;
            t = t->next;
            continue;
        }
        if (!seg_named && t->kind == TK_IDENT) {
            // 借用マーカー ro / rw は、後ろに別の識別子が続けば名前ではない
            if ((sem_name_is(t->str, t->len, "ro") || sem_name_is(t->str, t->len, "rw"))
                    && t->next && t->next->kind == TK_IDENT) {
                t = t->next;
                continue;
            }
            if (is_method && idx == 0) {
                sem_emit_tok(t, ST_VARIABLE, SM_SELFREF);
            } else {
                sem_emit_tok(t, ST_PARAMETER, 0);
            }
            sem_record_param(rec, t);
            seg_named = true;
            t = t->next;
            continue;
        }
        t = t->next;
    }
    return t;
}

// 関数定義位置: 名前・引数・戻り値注釈
static void sem_walk_func_def(Function* f) {
    if (!f->name_tok || !sem_ptr_in_user(f->name_tok->str)) {
        return;
    }
    bool is_method = f->klass != NULL;
    sem_emit_tok(f->name_tok, is_method ? ST_METHOD : ST_FUNCTION, SM_DECLARATION);
    Token* t = f->name_tok->next;
    if (sem_tok_is_sym(t, "<")) {
        t = sem_walk_type_span(t, f->klass);
    }
    if (sem_tok_is_sym(t, "(")) {
        t = sem_walk_params(t, f->klass, is_method, sem_params_for(f));
        if (sem_tok_is_sym(t, "->")) {
            sem_walk_type_span(t->next, f->klass);
        }
    }
}

// ラムダの定義位置: node->tok が開始トークン（fn キーワード / `(` / 引数名）
static void sem_walk_lambda_def(Node* node) {
    Function* f = node->func;
    Token* kw = node->tok;
    if (!f || !kw || f->is_placeholder) {
        return;
    }
    if (kw->kind == TK_KEYWORD && kw->keyword == KW_DEF) {
        sem_walk_func_def(f);
        return;
    }
    SemParams* rec = sem_params_for(f);
    if (kw->kind == TK_KEYWORD && kw->keyword == KW_FN) {
        Token* t = kw->next;
        if (sem_tok_is_sym(t, "(")) {
            t = sem_walk_params(t, NULL, false, rec);
            if (sem_tok_is_sym(t, "->")) {
                sem_walk_type_span(t->next, NULL);
            }
        }
        return;
    }
    if (sem_tok_is_sym(kw, "(")) {
        // 括弧つき引数: 旧 `(x, y) ->` と新 `(x: int, $a: [int]) -> int =>` の両方に対応
        Token* t = sem_walk_params(kw, NULL, false, rec);
        if (f->is_fat_lambda && sem_tok_is_sym(t, "->")) {
            sem_walk_type_span(t->next, NULL);
        }
        return;
    }
    if (kw->kind == TK_IDENT) {
        // 単一引数 (`x ->` / `x =>`)
        sem_emit_tok(kw, ST_PARAMETER, 0);
        sem_record_param(rec, kw);
    }
}

// クラス定義位置: 名前・型引数・フィールド
static void sem_walk_class(Class* k) {
    if (!k->decl_tok || !sem_ptr_in_user(k->decl_tok->str)) {
        return;
    }
    sem_emit_tok(k->decl_tok, ST_CLASS, 0);
    // 型引数 `<T, ...>` の内側は型として出す
    Token* t = k->decl_tok->next;
    if (sem_tok_is_sym(t, "<")) {
        int angle = 0;
        for (t = t->next; t; t = t->next) {
            if (t->kind == TK_SYMBOL && t->str[0] == '>') {
                angle -= t->len;
                if (angle <= 0) {
                    break;
                }
                continue;
            }
            if (sem_tok_is_sym(t, "<")) {
                angle++;
                continue;
            }
            if (t->kind == TK_IDENT) {
                sem_emit_tok(t, ST_TYPE, 0);
            }
        }
    }
    // フィールド: Field.name は定義トークンの文字列そのものを指すので、
    // 宣言トークンからポインタ一致で辿れる。フィールドの並びは宣言順
    // とは限らないため、フィールドごとに先頭から探し直す
    for (Field* f = k->fields; f; f = f->next) {
        Token* scan = k->decl_tok;
        while (scan && scan->str != f->name) {
            scan = scan->next;
        }
        if (!scan) {
            continue;
        }
        sem_emit_tok(scan, ST_PROPERTY, 0);
        if (sem_tok_is_sym(scan->next, ":")) {
            sem_walk_type_span(scan->next->next, k);
        }
    }
}

static void sem_collect_defs(Function* user_prog) {
    for (Class* k = spell_all_classes(); k; k = k->next) {
        sem_walk_class(k);
    }
    for (Function* f = user_prog; f; f = f->next) {
        if (!f->is_lambda) {
            sem_walk_func_def(f);
        }
    }
}

// ---- 使用位置の走査（型検査後の AST） ----

// 走査済みノードの集合。書き換えで共有された部分木や、ジェネリクス
// 実体化と元の本体のような重複を、二重に歩かないために使う
static Node** sem_seen;
static long sem_seen_cap;
static long sem_seen_count;

static bool sem_mark_seen(Node* n) {
    if (!sem_seen) {
        sem_seen_cap = 1 << 15;
        sem_seen = calloc((size_t)sem_seen_cap, sizeof(Node*));
    }
    if ((sem_seen_count + 1) * 2 > sem_seen_cap) {
        Node** old = sem_seen;
        long old_cap = sem_seen_cap;
        sem_seen_cap *= 2;
        sem_seen = calloc((size_t)sem_seen_cap, sizeof(Node*));
        for (long i = 0; i < old_cap; i++) {
            if (old[i]) {
                size_t h = ((uintptr_t)old[i] >> 4) & (size_t)(sem_seen_cap - 1);
                while (sem_seen[h]) {
                    h = (h + 1) & (size_t)(sem_seen_cap - 1);
                }
                sem_seen[h] = old[i];
            }
        }
        free(old);
    }
    size_t h = ((uintptr_t)n >> 4) & (size_t)(sem_seen_cap - 1);
    while (sem_seen[h]) {
        if (sem_seen[h] == n) {
            return false;
        }
        h = (h + 1) & (size_t)(sem_seen_cap - 1);
    }
    sem_seen[h] = n;
    sem_seen_count++;
    return true;
}

typedef struct SemCtx {
    Function* func;
    struct SemCtx* outer;
} SemCtx;

static long sem_budget;
static int sem_depth;
#define SEM_MAX_DEPTH 500

static void sem_walk_node(Node* n, SemCtx* ctx);

static void sem_walk_chain(Node* n, SemCtx* ctx) {
    for (; n; n = n->next) {
        sem_walk_node(n, ctx);
    }
}

// 本物の識別子ノードか。parse が作る識別子ノードは name が
// トークンの文字列そのものを指す。型検査が合成するスロットノードは
// 位置のためだけにトークンを借り、name を持たない（または別の
// 文字列を指す）ため、このポインタ一致で区別できる
static bool sem_is_ident_node(Node* n) {
    return n->tok && n->name && n->name == n->tok->str && n->len == n->tok->len;
}

// ローカル変数の使用位置。引数は parse の登録順どおり先頭スロットに
// 並ぶ（i 番目はオフセット layout_param_offset(i)）ため、オフセットで引数と判別
// できる。メソッドの先頭は self
static void sem_classify_lvar(Node* n, SemCtx* ctx) {
    if (!sem_is_ident_node(n)) {
        return;
    }
    Function* f = ctx ? ctx->func : NULL;
    if (f) {
        for (int i = 0; i < f->nparams && i < 6; i++) {
            if (n->offset == layout_param_offset(i)) {
                if (f->klass && i == 0) {
                    sem_emit_tok(n->tok, ST_VARIABLE, SM_SELFREF);
                } else {
                    sem_emit_tok(n->tok, ST_PARAMETER, 0);
                }
                return;
            }
        }
    }
    sem_emit_tok(n->tok, ST_VARIABLE, 0);
}

// 捕捉変数はスロットでなく名前でしか辿れない。内側の関数から順に
// 仮引数名と照合し、引数なら parameter（メソッドの self なら
// selfRef）、それ以外はローカル変数として出す
static void sem_classify_capvar(Node* n, SemCtx* ctx) {
    if (!sem_is_ident_node(n)) {
        return;
    }
    for (SemCtx* c = ctx; c; c = c->outer) {
        SemParams* sp = c->func ? sem_params_find(c->func) : NULL;
        if (!sp) {
            continue;
        }
        for (int i = 0; i < sp->count; i++) {
            if (sp->lens[i] == n->len && !memcmp(sp->names[i], n->name, (size_t)n->len)) {
                if (c->func->klass && i == 0) {
                    sem_emit_tok(n->tok, ST_VARIABLE, SM_SELFREF);
                } else {
                    sem_emit_tok(n->tok, ST_PARAMETER, 0);
                }
                return;
            }
        }
    }
    sem_emit_tok(n->tok, ST_VARIABLE, 0);
}

static void sem_walk_node(Node* n, SemCtx* ctx) {
    if (!n || sem_budget-- <= 0 || sem_depth >= SEM_MAX_DEPTH) {
        return;
    }
    if (!sem_mark_seen(n)) {
        return;
    }
    sem_depth++;
    if (n->kind == ND_LAMBDA) {
        // 本体はラムダ自身を文脈にして歩く（捕捉の分類が外側を
        // 辿れるよう、文脈の鎖を積む）
        Function* lf = n->func;
        if (lf) {
            sem_walk_lambda_def(n);
            SemCtx inner = { lf, ctx };
            sem_walk_chain(lf->body, &inner);
        }
        sem_depth--;
        return;
    }
    switch (n->kind) {
    case ND_LVAR:
        sem_classify_lvar(n, ctx);
        break;
    case ND_GVAR:
        if (sem_is_ident_node(n)) {
            sem_emit_tok(n->tok, ST_VARIABLE, 0);
        }
        break;
    case ND_CAPVAR:
        sem_classify_capvar(n, ctx);
        break;
    case ND_FUNCREF:
        if (sem_tok_matches(n->tok, n->name, n->len)) {
            if (n->klass) {
                sem_emit_tok(n->tok, ST_CLASS, 0);
            } else if (n->func) {
                sem_emit_tok(n->tok, ST_FUNCTION, 0);
            }
        }
        break;
    case ND_FUNCALL:
        if (n->tok && n->tok->kind == TK_IDENT && sem_ptr_in_user(n->tok->str)) {
            // print / eprint は型検査で __println 等へ名前が書き換わる
            // ため、元の綴りで判定する
            bool is_print = sem_name_is(n->tok->str, n->tok->len, "print")
                    || sem_name_is(n->tok->str, n->tok->len, "eprint");
            if (is_print && (n->func || n->builtin
                    || sem_name_is(n->name, n->len, "__println")
                    || sem_name_is(n->name, n->len, "__eprintln")
                    || sem_name_is(n->name, n->len, "__print_int_array"))) {
                sem_emit_tok(n->tok, ST_FUNCTION, 0);
            } else if (sem_tok_matches(n->tok, n->name, n->len)) {
                if (n->klass) {
                    // 構築（コンストラクタの解決先が付いている）
                    sem_emit_tok(n->tok, ST_CLASS, 0);
                } else if (n->func || n->builtin) {
                    sem_emit_tok(n->tok, ST_FUNCTION, 0);
                }
            }
            // 構築の型引数 `Deque<str>(...)` と型渡し `Deque(Pos2)` の型名
            if (n->ctor_targ_count > 0) {
                Token* t = n->tok->next;
                if (sem_tok_is_sym(t, "<")) {
                    sem_walk_type_span(t, NULL);
                } else if (n->ctor_type_arg && sem_tok_is_sym(t, "(")) {
                    sem_walk_type_span(t->next, NULL);
                }
            }
        }
        break;
    case ND_MEMBER:
    case ND_MCALL:
        if (sem_tok_matches(n->tok, n->name, n->len)) {
            if (n->func) {
                sem_emit_tok(n->tok, ST_METHOD, 0);
            } else if (n->klass) {
                for (Field* f = n->klass->fields; f; f = f->next) {
                    if (f->len == n->len && !memcmp(f->name, n->name, (size_t)f->len)) {
                        sem_emit_tok(n->tok, ST_PROPERTY, 0);
                        break;
                    }
                }
            }
        }
        break;
    case ND_APPEND:
    case ND_RANGESUM:
        if (n->kind == ND_RANGESUM && n->val >= 3) {
            break;
        }
        // 配列への append（step 65）と区間和 sum（step 164）は
        // 組み込みノードへ書き換えられる。メンバ名の位置は
        // メソッドとして出す
        if (sem_tok_matches(n->tok, n->name, n->len)) {
            sem_emit_tok(n->tok, ST_METHOD, 0);
        }
        break;
    case ND_LEN:
        // `.len` は ND_LEN へ書き換えられる。フィールドとして出す
        sem_emit_tok(n->tok, ST_PROPERTY, 0);
        break;
    case ND_MINMAX:
        if (sem_tok_matches(n->tok, n->name, n->len)) {
            sem_emit_tok(n->tok, ST_FUNCTION, 0);
        }
        break;
    case ND_ASSIGN:
        // 束縛への型注釈 `x: 型 = ...`
        if (n->anno && n->left_child
                && (n->left_child->kind == ND_LVAR || n->left_child->kind == ND_GVAR)) {
            Token* t = n->left_child->tok;
            if (t && sem_tok_is_sym(t->next, ":")) {
                sem_walk_type_span(t->next->next, ctx && ctx->func ? ctx->func->klass : NULL);
            }
        }
        break;
    default:
        break;
    }
    sem_walk_chain(n->left_child, ctx);
    sem_walk_chain(n->right_child, ctx);
    sem_walk_chain(n->cond, ctx);
    sem_walk_chain(n->then, ctx);
    sem_walk_chain(n->els, ctx);
    sem_walk_chain(n->init, ctx);
    sem_walk_chain(n->inc, ctx);
    sem_walk_chain(n->body, ctx);
    sem_walk_chain(n->args, ctx);
    sem_walk_chain(n->drop_frees, ctx);
    sem_walk_chain(n->proj_key, ctx);
    sem_walk_chain(n->reresolve, ctx);
    sem_depth--;
}

static void sem_collect_uses(Function* user_prog) {
    sem_budget = 4000000;
    for (Function* f = user_prog; f; f = f->next) {
        SemCtx ctx = { f, NULL };
        sem_walk_chain(f->body, &ctx);
    }
}

// 型検査前の形でしか残らない融合対象の呼び出しを先に拾う。
// 内包表記の直後の .sum() / .len() / .min() / .max() は、型検査の
// 融合（step 135）で呼び出しノードごと蓄積ブロックへ置き換わり、
// メンバ名のトークンは合成ノードへ位置として借用されるだけになる
// ため、型検査後の木からは拾えない。融合しない形（クラス要素の
// sum 等）では型検査後の走査も同じトークンを出すので、重複は
// 最終段の除去で落ちる
static int sem_pre_depth;

static void sem_pre_walk(Node* n) {
    if (!n || sem_pre_depth >= SEM_MAX_DEPTH) {
        return;
    }
    sem_pre_depth++;
    for (Node* c = n; c; c = c->next) {
        if ((c->kind == ND_MCALL || c->kind == ND_MEMBER)
                && c->left_child && c->left_child->kind == ND_COMPREHENSION
                && sem_tok_matches(c->tok, c->name, c->len)) {
            if (c->kind == ND_MCALL
                    && (sem_name_is(c->name, c->len, "sum") || sem_name_is(c->name, c->len, "len")
                        || sem_name_is(c->name, c->len, "min") || sem_name_is(c->name, c->len, "max"))) {
                sem_emit_tok(c->tok, ST_METHOD, 0);
            } else if (c->kind == ND_MEMBER && sem_name_is(c->name, c->len, "len")) {
                sem_emit_tok(c->tok, ST_PROPERTY, 0);
            }
        }
        if (c->kind == ND_LAMBDA && c->func) {
            sem_pre_walk(c->func->body);
        }
        sem_pre_walk(c->left_child);
        sem_pre_walk(c->right_child);
        sem_pre_walk(c->cond);
        sem_pre_walk(c->then);
        sem_pre_walk(c->els);
        sem_pre_walk(c->init);
        sem_pre_walk(c->inc);
        sem_pre_walk(c->body);
        sem_pre_walk(c->args);
        sem_pre_walk(c->drop_frees);
        sem_pre_walk(c->proj_key);
        sem_pre_walk(c->reresolve);
    }
    sem_pre_depth--;
}

static void sem_collect_pre(Function* user_prog) {
    for (Function* f = user_prog; f; f = f->next) {
        sem_pre_depth = 0;
        sem_pre_walk(f->body);
    }
}

// ソートし、重複（同じ範囲）と重なりを取り除く。LSP は重なる
// トークンを許さない
static int sem_raw_cmp(const void* a, const void* b) {
    const SemRaw* x = a;
    const SemRaw* y = b;
    if (x->offset != y->offset) {
        return x->offset < y->offset ? -1 : 1;
    }
    if (x->len != y->len) {
        return x->len < y->len ? -1 : 1;
    }
    if (x->type != y->type) {
        return x->type - y->type;
    }
    return x->mods - y->mods;
}

static void sem_finalize(void) {
    if (sem_raw_count > 1) {
        qsort(sem_raws, (size_t)sem_raw_count, sizeof(SemRaw), sem_raw_cmp);
    }
    long w = 0;
    long prev_end = -1;
    for (long i = 0; i < sem_raw_count; i++) {
        SemRaw* r = &sem_raws[i];
        if (r->offset < prev_end) {
            continue;
        }
        sem_raws[w++] = *r;
        prev_end = r->offset + r->len;
    }
    sem_raw_count = w;
}

// 子から親へ渡す固定長レコード
typedef struct {
    int64_t offset;
    int64_t len;
    int32_t type;
    int32_t mods;
} SemWire;

// 子プロセス側: 診断の run_check_child と同じ流儀でパイプラインを
// 回し、意味トークンの素データをパイプへ書いて _exit する
static void run_semantic_child(const char* text, int out_fd, int is_prelude) {
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
    }
    char* copy = strdup(text);
    sem_src = copy;
    sem_src_len = (long)strlen(copy);
    sem_scan_comments(copy, sem_src_len);
    if (setjmp(*error_capture_begin()) == 0) {
        Function* prog = NULL;
        if (!is_prelude) {
            char prelude_path[4096];
            spell_prelude_path(prelude_path, sizeof(prelude_path));
            prog = load_program_prelude(prelude_path);
        }
        Function* user_prog = load_program_text(copy, (char*)"spell-lsp");
        if (prog) {
            Function* tail = prog;
            while (tail->next) {
                tail = tail->next;
            }
            tail->next = user_prog;
        } else {
            prog = user_prog;
        }
        // 定義位置は型検査なしで拾える。型エラーで打ち切られても残る
        sem_collect_defs(user_prog);
        // 融合で消える呼び出しは、型検査前の形のうちに拾う
        sem_collect_pre(user_prog);
        error_capture_set_continue(true);
        desugar(prog);
        typecheck(prog);
        error_capture_set_continue(false);
        sem_collect_uses(user_prog);
    }
    error_capture_end();
    sem_finalize();
    int64_t count = sem_raw_count;
    const char* p = (const char*)&count;
    long left = (long)sizeof(count);
    while (left > 0) {
        ssize_t n = write(out_fd, p, (size_t)left);
        if (n <= 0) {
            break;
        }
        p += n;
        left -= n;
    }
    for (long i = 0; i < sem_raw_count; i++) {
        SemWire w;
        w.offset = sem_raws[i].offset;
        w.len = sem_raws[i].len;
        w.type = sem_raws[i].type;
        w.mods = sem_raws[i].mods;
        const char* q = (const char*)&w;
        long l = (long)sizeof(w);
        while (l > 0) {
            ssize_t n = write(out_fd, q, (size_t)l);
            if (n <= 0) {
                break;
            }
            q += n;
            l -= n;
        }
    }
    _exit(0);
}

// initialize で交渉した結果: true なら列は UTF-8（バイト）
// 単位、false なら LSP 標準の UTF-16 単位
static bool client_prefers_utf8;

// 診断側で定義される判定（宣言だけ先に置く）
static int uri_is_prelude(const char* uri);

// バイト範囲 [start, end) の列幅を、交渉したエンコーディング単位で数える
static long sem_col_units(const char* text, long start, long end, bool utf16) {
    if (!utf16) {
        // UTF-8 の位置はバイト単位（文字数ではない）
        return end - start;
    }
    long units = 0;
    long i = start;
    while (i < end) {
        long step = utf8_len_at(text, i);
        if (i + step > end) {
            step = end - i;
        }
        if (step <= 0) {
            step = 1;
        }
        // BMP 外の文字は UTF-16 ではサロゲートペアで2単位
        units += (step == 4) ? 2 : 1;
        i += step;
    }
    return units;
}

// ===== 未定義変数の検出（step 144） =====
//
// 型検査の step 79 は大半の未定義読みを拾うが、複合代入の対象
// （`x += 1` や `x++` の x）は「読み＋書き」であるにもかかわらず、
// 型検査が対象へ型を記録する都合で未定義検査をすり抜け、未初期化の
// 読みが静かに通ってしまう。そこで診断の子プロセスでは、パース
// 直後の木を独自に歩いて「束縛が一度も無い変数の読み」を集め、
// 型検査由来の診断と位置で突き合わせて、漏れている分だけを
// severity Error の診断として追加する（先輩指示: LSP でのみ出す。
// コンパイラ本体の挙動は変えない）。
//
// 判定はフロー非感応: 束縛（引数・代入の対象・入力の対象・型注釈
// つき宣言・for / 内包表記のループ変数・複数代入の対象・矢印の
// 格納側）が関数全体（ローカルはオフセット単位）／プログラム全体
// （グローバルは名前単位）に1つでもあれば、その読みは定義済みと
// する。複合代入の対象だけは束縛に数えず、読みとして扱う。
// ローカルをオフセットだけで照合できるのは、パーサが関数の中で
// オフセットを再利用しないため（parse.c の locals_hw: 高水位より
// 小さいオフセットは割り当て直す）。兄弟ブロックの別変数と衝突は
// しないが、この前提はパーサ側の性質に依存する。
// パースが通れば型検査の成否によらず集められる（run_check_child が
// desugar の前に呼ぶ）。位置が利用者の文書内にある読みだけを出す。

typedef struct {
    long start; // バイトオフセット
    long end;
    const char* name; // ソース本文を指す（tok->str）。コピーは持たない
    int name_len;
} UndefUse;

static UndefUse* undef_uses;
static long undef_use_count;
static long undef_use_cap;
// print の名前つき引数（step 151）の対象を束縛として扱うか。
// 利用者定義の print がある場合、名前つき引数は代入式の位置引数
// へ戻されるため対象も束縛になる。組み込み print の場合は
// オプション名にすぎず、対象は束縛でも読みでもない
static bool undef_print_shadowed;

// 名前つき引数の列の要素が、名前つき引数の形（対象が素の変数な
// 代入式）かどうか。parse は名前つき引数の後に置かれた位置引数も
// 並び順を保って同じ列へ繋ぐため、形で見分ける（型検査側の
// print_named_shape と同じ判定）
static bool undef_named_shape(Node* na) {
    if (!na || na->kind != ND_ASSIGN || !na->left_child) {
        return false;
    }
    return na->left_child->kind == ND_LVAR
        || na->left_child->kind == ND_GVAR
        || na->left_child->kind == ND_CAPVAR;
}

typedef struct UndefCtx UndefCtx;
struct UndefCtx {
    Function* fn;
    UndefCtx* outer;
    UndefCtx* next_all;
    int* offs; // 束縛されたローカルのオフセット
    long noffs;
    long capoffs;
    char** names; // 束縛されたローカルの名前（捕捉の照合用）
    int* name_lens;
    long nnames;
    long capnames;
    int param_offs[6]; // 引数のオフセット（step 148: 未使用判定の引数除外用）
    int nparam_offs;
};

static UndefCtx* undef_ctxs;

// プログラム全体で束縛されたグローバルの名前
static char** undef_gnames;
static int* undef_gname_lens;
static long undef_gname_count;
static long undef_gname_cap;

static int undef_depth;
#define UNDEF_MAX_DEPTH 1000

// ループ分解（step 159）の合成された分解代入。for 文の本体先頭に
// 置かれるため判定走査でも辿られるが、その書き込みは束縛そのもの
// であって本体での使用ではない（未使用警告のループ変数救済に
// 数えると葉が常に使用済みになってしまう）
static Node** undef_synthetic_unpacks;
static long undef_synthetic_unpack_count;
static long undef_synthetic_unpack_cap;

static void undef_note_synthetic_unpack(Node* n) {
    if (undef_synthetic_unpack_count == undef_synthetic_unpack_cap) {
        undef_synthetic_unpack_cap = undef_synthetic_unpack_cap
            ? undef_synthetic_unpack_cap * 2 : 16;
        undef_synthetic_unpacks = realloc(undef_synthetic_unpacks,
                (size_t)undef_synthetic_unpack_cap * sizeof(Node*));
    }
    undef_synthetic_unpacks[undef_synthetic_unpack_count++] = n;
}

static bool undef_is_synthetic_unpack(Node* n) {
    for (long i = 0; i < undef_synthetic_unpack_count; i++) {
        if (undef_synthetic_unpacks[i] == n) {
            return true;
        }
    }
    return false;
}

static void undef_ctx_add_off(UndefCtx* ctx, int off) {
    for (long i = 0; i < ctx->noffs; i++) {
        if (ctx->offs[i] == off) {
            return;
        }
    }
    if (ctx->noffs == ctx->capoffs) {
        ctx->capoffs = ctx->capoffs ? ctx->capoffs * 2 : 16;
        ctx->offs = realloc(ctx->offs, (size_t)ctx->capoffs * sizeof(int));
    }
    ctx->offs[ctx->noffs++] = off;
}

static void undef_ctx_add_name(UndefCtx* ctx, char* name, int len) {
    for (long i = 0; i < ctx->nnames; i++) {
        if (ctx->name_lens[i] == len && !memcmp(ctx->names[i], name, (size_t)len)) {
            return;
        }
    }
    if (ctx->nnames == ctx->capnames) {
        ctx->capnames = ctx->capnames ? ctx->capnames * 2 : 16;
        ctx->names = realloc(ctx->names, (size_t)ctx->capnames * sizeof(char*));
        ctx->name_lens = realloc(ctx->name_lens, (size_t)ctx->capnames * sizeof(int));
    }
    ctx->names[ctx->nnames] = name;
    ctx->name_lens[ctx->nnames] = len;
    ctx->nnames++;
}

static bool undef_gname_has(const char* name, int len) {
    for (long i = 0; i < undef_gname_count; i++) {
        if (undef_gname_lens[i] == len && !memcmp(undef_gnames[i], name, (size_t)len)) {
            return true;
        }
    }
    return false;
}

static void undef_gname_add(char* name, int len) {
    if (undef_gname_has(name, len)) {
        return;
    }
    if (undef_gname_count == undef_gname_cap) {
        undef_gname_cap = undef_gname_cap ? undef_gname_cap * 2 : 32;
        undef_gnames = realloc(undef_gnames, (size_t)undef_gname_cap * sizeof(char*));
        undef_gname_lens = realloc(undef_gname_lens, (size_t)undef_gname_cap * sizeof(int));
    }
    undef_gnames[undef_gname_count] = name;
    undef_gname_lens[undef_gname_count] = len;
    undef_gname_count++;
}

// ===== 未使用変数の警告（step 148） =====
//
// step 144 の2段走査に相乗りし、「束縛されたのに読みが一度も無い
// 変数」を severity Warning で出す（先輩指示: LSP でのみ出す。
// コンパイラ本体の挙動は変えない）。第1段（束縛の収集）で束縛
// ごとに最初の束縛位置を記録し、第2段（読みの判定）で読み・書き
// の出現を束縛へ対応づけ、最後に読みが無い束縛を警告に変える。
//
// 対象はローカル変数（トップレベルのグローバルを含む）とループ
// 変数。引数（self を含む）は、コールバック等の都合で意図的に
// 使わないことが多いため対象外。名前が `_` で始まる変数も、
// 捨てるつもりの名前の慣習として警告しない。
// 読みには、通常の読み・複合代入の対象・append の対象（矢印の
// 格納側）・添字やメンバの受け手・メソッド呼び出しの受け手・
// 借用引数としての渡し・ラムダからの捕捉を含める（第2段が読みと
// して辿る出現がそのまま読みになる）。代入の対象としてだけ現れる
// ものは読みではない。ただしループ変数だけは、本体での代入
// （書き戻しループの書き込み先として使う形）を読みの代わりに
// 使用とみなす。判定は step 144 と同じくフロー非感応。

typedef struct UnusedBind UnusedBind;
struct UnusedBind {
    UndefCtx* ctx; // ローカルの所属文脈。グローバルは NULL
    int off; // ローカルのオフセット。グローバルは -1
    const char* name; // ソース本文を指す（tok->str）。コピーは持たない
    int name_len;
    long start, end; // 最初の束縛トークンの範囲（バイトオフセット）
    bool is_loop; // for / 内包表記のループ変数
    bool read; // 読みが1回でもあった
    bool written; // 代入の対象として現れた（ループ変数の救済用）
    UnusedBind* next;
};

static UnusedBind* unused_binds;

// 束縛を1件記録する。同じ変数の2回目以降の束縛は、報告位置を
// 最初の束縛に固定するため記録しない
static void unused_record_bind(UndefCtx* ctx, Node* v, bool is_loop) {
    if (!v || !v->name || !v->tok || v->tok->kind != TK_IDENT
            || !sem_ptr_in_user(v->tok->str)) {
        return;
    }
    if (v->tok->len >= 1 && v->tok->str[0] == '_') {
        return; // 捨てるつもりの名前は警告しない
    }
    bool global = (v->kind == ND_GVAR);
    if (!global && v->kind != ND_LVAR) {
        return;
    }
    if (global && unused_doc_is_prelude) {
        return; // prelude の公開グローバルは利用者向け API（step 153）
    }
    if (!global) {
        for (int i = 0; i < ctx->nparam_offs; i++) {
            if (ctx->param_offs[i] == v->offset) {
                return; // 引数は対象外
            }
        }
        for (UnusedBind* b = unused_binds; b; b = b->next) {
            if (b->ctx == ctx && b->off == v->offset) {
                return;
            }
        }
    } else {
        for (UnusedBind* b = unused_binds; b; b = b->next) {
            if (!b->ctx && b->name_len == v->tok->len
                    && !memcmp(b->name, v->tok->str, (size_t)v->tok->len)) {
                return;
            }
        }
    }
    UnusedBind* b = calloc(1, sizeof(UnusedBind));
    b->ctx = global ? NULL : ctx;
    b->off = global ? -1 : v->offset;
    b->name = v->tok->str;
    b->name_len = v->tok->len;
    b->start = (long)((uintptr_t)v->tok->str - (uintptr_t)sem_src);
    b->end = b->start + v->tok->len;
    b->is_loop = is_loop;
    b->next = unused_binds;
    unused_binds = b;
}

// 文脈がその名前を束縛しているか（step 144 の束縛情報で判定する。
// 引数や `_` 始まりの名前など、警告対象として記録されない束縛も含む）
static bool undef_ctx_has_name(UndefCtx* ctx, const char* name, int len) {
    for (long i = 0; i < ctx->nnames; i++) {
        if (ctx->name_lens[i] == len && !memcmp(ctx->names[i], name, (size_t)len)) {
            return true;
        }
    }
    return false;
}

// 変数ノードの出現を、記録済みの束縛へ対応づける。捕捉変数は
// step 144 の照合と同じく、内側の文脈から順に名前で探し、
// 無ければグローバルを探す。ただし、外側の文脈に同名の束縛が
// あれば（引数や `_` 始まりなど警告対象でない束縛でも）捕捉は
// その束縛を指すので、そこで探索を止め、無関係な同名グローバル
// へフォールバックしない
static UnusedBind* unused_find_var(UndefCtx* ctx, Node* v) {
    if (!v || !v->name) {
        return NULL;
    }
    if (v->kind == ND_LVAR) {
        for (UnusedBind* b = unused_binds; b; b = b->next) {
            if (b->ctx == ctx && b->off == v->offset) {
                return b;
            }
        }
        return NULL;
    }
    if (v->kind == ND_GVAR) {
        for (UnusedBind* b = unused_binds; b; b = b->next) {
            if (!b->ctx && b->name_len == v->len
                    && !memcmp(b->name, v->name, (size_t)v->len)) {
                return b;
            }
        }
        return NULL;
    }
    if (v->kind == ND_CAPVAR) {
        for (UndefCtx* c = ctx; c; c = c->outer) {
            if (!undef_ctx_has_name(c, v->name, v->len)) {
                continue;
            }
            for (UnusedBind* b = unused_binds; b; b = b->next) {
                if (b->ctx == c && b->name_len == v->len
                        && !memcmp(b->name, v->name, (size_t)v->len)) {
                    return b;
                }
            }
            return NULL; // この文脈の束縛が捕捉先。警告対象でなくても止める
        }
        for (UnusedBind* b = unused_binds; b; b = b->next) {
            if (!b->ctx && b->name_len == v->len
                    && !memcmp(b->name, v->name, (size_t)v->len)) {
                return b;
            }
        }
    }
    return NULL;
}

static void unused_mark_read(UndefCtx* ctx, Node* v) {
    UnusedBind* b = unused_find_var(ctx, v);
    if (b) {
        b->read = true;
    }
}

static void unused_mark_write(UndefCtx* ctx, Node* v) {
    UnusedBind* b = unused_find_var(ctx, v);
    if (b) {
        b->written = true;
    }
}

// 関数の文脈を作る。引数（オフセット layout_param_offset(i)）は束縛として登録し、
// 引数名は意味ハイライトの収集（sem_collect_defs /
// sem_walk_lambda_def）が控えた一覧から引いて捕捉の照合に使う
static UndefCtx* undef_ctx_new(Function* fn, UndefCtx* outer) {
    UndefCtx* ctx = calloc(1, sizeof(UndefCtx));
    ctx->fn = fn;
    ctx->outer = outer;
    ctx->next_all = undef_ctxs;
    undef_ctxs = ctx;
    for (int i = 0; i < fn->nparams && i < 6; i++) {
        undef_ctx_add_off(ctx, layout_param_offset(i));
        ctx->param_offs[ctx->nparam_offs++] = layout_param_offset(i);
    }
    SemParams* sp = sem_params_find(fn);
    if (sp) {
        for (int i = 0; i < sp->count; i++) {
            undef_ctx_add_name(ctx, (char*)sp->names[i], (int)sp->lens[i]);
        }
    }
    return ctx;
}

static UndefCtx* undef_ctx_find(Function* fn) {
    for (UndefCtx* c = undef_ctxs; c; c = c->next_all) {
        if (c->fn == fn) {
            return c;
        }
    }
    return NULL;
}

// ---- 第1段: 束縛の収集 ----

static void undef_bind_var(UndefCtx* ctx, Node* v, bool is_loop) {
    if (!v || !v->name) {
        return;
    }
    if (v->kind == ND_LVAR) {
        undef_ctx_add_off(ctx, v->offset);
        undef_ctx_add_name(ctx, v->name, v->len);
    } else if (v->kind == ND_GVAR) {
        undef_gname_add(v->name, v->len);
    }
    // 未使用変数の警告（step 148）: 束縛の位置も併せて記録する
    unused_record_bind(ctx, v, is_loop);
}

// 多重代入の対象を束縛として記録する。分解代入の対象グループ
// （step 156）は葉まで再帰する。is_loop はループ分解（step 159）
// の葉をループ変数として記録するための印
static void undef_bind_target(UndefCtx* ctx, Node* t, bool is_loop) {
    if (!t) {
        return;
    }
    if (t->kind == ND_TGROUP) {
        for (Node* c = t->body; c; c = c->next) {
            undef_bind_target(ctx, c, is_loop);
        }
        return;
    }
    // 対象位置の `_` は捨て葉で束縛にならない（コンパイラの
    // collect_def_target と同じ扱い。step 156 の Luna レビュー裁定）
    if ((t->kind == ND_LVAR || t->kind == ND_GVAR)
            && t->name && t->len == 1 && t->name[0] == '_') {
        return;
    }
    undef_bind_var(ctx, t, is_loop);
}

static void undef_collect_chain(Node* n, UndefCtx* ctx);

static void undef_collect_node(Node* n, UndefCtx* ctx) {
    if (!n || undef_depth >= UNDEF_MAX_DEPTH) {
        return;
    }
    if (n->kind == ND_LAMBDA) {
        // ラムダ本体は別の関数として個別に集める（next は呼び出し側で）
        if (n->func) {
            sem_walk_lambda_def(n);
            UndefCtx* child = undef_ctx_new(n->func, ctx);
            undef_collect_chain(n->func->body, child);
        }
        return;
    }
    undef_depth++;
    switch (n->kind) {
    case ND_ASSIGN:
        undef_bind_var(ctx, n->left_child, false);
        break;
    case ND_MULTIASSIGN:
        for (Node* t = n->body; t; t = t->next) {
            undef_bind_target(ctx, t, false);
        }
        break;
    case ND_FOR:
    case ND_COMPREHENSION:
        undef_bind_var(ctx, n->left_child, true);
        // ループ分解（step 159）の葉もループ変数として記録する
        // （for 文では本体先頭の分解代入からも拾われるが、未使用
        // 警告の記録は最初のものが残るため、ここで先に記録する）
        if (n->unpack_stmt) {
            undef_note_synthetic_unpack(n->unpack_stmt);
            for (Node* t = n->unpack_stmt->body; t; t = t->next) {
                undef_bind_target(ctx, t, true);
            }
        }
        break;
    case ND_ARROW_L:
        // 矢印の格納側は束縛（型検査の collect_defs と同じ扱い）
        undef_bind_var(ctx, n->left_child, false);
        break;
    case ND_ARROW_R:
        undef_bind_var(ctx, n->right_child, false);
        break;
    default:
        break;
    }
    undef_collect_chain(n->left_child, ctx);
    undef_collect_chain(n->right_child, ctx);
    undef_collect_chain(n->cond, ctx);
    undef_collect_chain(n->then, ctx);
    undef_collect_chain(n->els, ctx);
    undef_collect_chain(n->init, ctx);
    undef_collect_chain(n->inc, ctx);
    undef_collect_chain(n->body, ctx);
    undef_collect_chain(n->args, ctx);
    // print の名前つき引数（step 151）: 組み込み print では値だけを
    // たどる（対象は束縛ではない）。利用者定義の print がある場合は
    // 代入式そのものとしてたどる。名前つき引数の形でない要素
    // （後に置かれた位置引数）は式そのものとしてたどる
    if (n->named_args) {
        if (undef_print_shadowed) {
            undef_collect_chain(n->named_args, ctx);
        } else {
            for (Node* na = n->named_args; na; na = na->next) {
                if (undef_named_shape(na)) {
                    undef_collect_chain(na->right_child, ctx);
                } else {
                    undef_collect_node(na, ctx);
                }
            }
        }
    }
    undef_depth--;
}

static void undef_collect_chain(Node* n, UndefCtx* ctx) {
    for (Node* c = n; c; c = c->next) {
        undef_collect_node(c, ctx);
    }
}

// ---- 第2段: 読みの判定 ----

static void undef_record_use(Node* v) {
    if (!v->name || !v->tok || v->tok->kind != TK_IDENT || !sem_ptr_in_user(v->tok->str)) {
        return;
    }
    long start = (long)((uintptr_t)v->tok->str - (uintptr_t)sem_src);
    for (long i = 0; i < undef_use_count; i++) {
        if (undef_uses[i].start == start) {
            return;
        }
    }
    if (undef_use_count == undef_use_cap) {
        undef_use_cap = undef_use_cap ? undef_use_cap * 2 : 64;
        undef_uses = realloc(undef_uses, (size_t)undef_use_cap * sizeof(UndefUse));
    }
    UndefUse* u = &undef_uses[undef_use_count++];
    u->start = start;
    u->end = start + v->tok->len;
    u->name = v->tok->str;
    u->name_len = v->tok->len;
}

static bool undef_ctx_has_off(UndefCtx* ctx, int off) {
    for (long i = 0; i < ctx->noffs; i++) {
        if (ctx->offs[i] == off) {
            return true;
        }
    }
    return false;
}

// 捕捉変数の照合: 内側の文脈から順に、束縛された名前とグローバルで探す
static bool undef_name_bound(UndefCtx* ctx, char* name, int len) {
    for (UndefCtx* c = ctx; c; c = c->outer) {
        for (long i = 0; i < c->nnames; i++) {
            if (c->name_lens[i] == len && !memcmp(c->names[i], name, (size_t)len)) {
                return true;
            }
        }
    }
    return undef_gname_has(name, len);
}

static void undef_judge_chain(Node* n, UndefCtx* ctx);

// 代入先として現れた場所の内側の読み（添え字・基底など）だけを判定する。
// 素の変数が対象そのものなら束縛なので判定しない
static void undef_judge_target_inner(Node* t, UndefCtx* ctx) {
    if (!t || t->kind == ND_LVAR || t->kind == ND_GVAR) {
        return;
    }
    undef_judge_chain(t, ctx);
}

// 多重代入の対象を書き込みとして判定する。分解代入の対象グループ
// （step 156）は葉まで再帰する
static void undef_judge_target(UndefCtx* ctx, Node* t) {
    if (!t) {
        return;
    }
    if (t->kind == ND_TGROUP) {
        for (Node* c = t->body; c; c = c->next) {
            undef_judge_target(ctx, c);
        }
        return;
    }
    unused_mark_write(ctx, t);
    undef_judge_target_inner(t, ctx);
}

static void undef_judge_node(Node* n, UndefCtx* ctx) {
    if (!n || undef_depth >= UNDEF_MAX_DEPTH) {
        return;
    }
    switch (n->kind) {
    case ND_LAMBDA:
        // 本体はその関数の文脈で別途判定する（undef_analyze の後段）
        return;
    case ND_LVAR:
        unused_mark_read(ctx, n);
        if (n->name && !undef_ctx_has_off(ctx, n->offset)) {
            undef_record_use(n);
        }
        return;
    case ND_GVAR:
        unused_mark_read(ctx, n);
        if (n->name && !undef_gname_has(n->name, n->len)) {
            undef_record_use(n);
        }
        return;
    case ND_CAPVAR:
        unused_mark_read(ctx, n);
        if (n->name && !undef_name_bound(ctx, n->name, n->len)) {
            undef_record_use(n);
        }
        return;
    case ND_ASSIGN:
        // 素の変数が対象そのものなら書き込み（step 148 の書き記録用）
        unused_mark_write(ctx, n->left_child);
        undef_judge_target_inner(n->left_child, ctx);
        undef_judge_chain(n->right_child, ctx);
        return;
    case ND_OPASSIGN:
        // 複合代入の対象は読み＋書き。他に束縛が無ければ未定義
        if (n->left_child && (n->left_child->kind == ND_LVAR
                || n->left_child->kind == ND_GVAR
                || n->left_child->kind == ND_CAPVAR)) {
            undef_judge_node(n->left_child, ctx);
            unused_mark_write(ctx, n->left_child);
        } else {
            undef_judge_target_inner(n->left_child, ctx);
        }
        undef_judge_chain(n->right_child, ctx);
        return;
    case ND_MULTIASSIGN:
        if (!undef_is_synthetic_unpack(n)) {
            for (Node* t = n->body; t; t = t->next) {
                undef_judge_target(ctx, t);
            }
        }
        undef_judge_chain(n->args, ctx);
        return;
    case ND_FOR:
        // ループ変数（left_child）は束縛。反復対象と本体・else を判定
        undef_judge_chain(n->init, ctx);
        undef_judge_chain(n->then, ctx);
        undef_judge_chain(n->els, ctx);
        return;
    case ND_COMPREHENSION:
        // ループ変数（left_child）は束縛。対象式は外側の評価だが、
        // オフセットが外側の変数を指すため同じ文脈で判定できる
        undef_judge_chain(n->init, ctx);
        undef_judge_chain(n->right_child, ctx);
        undef_judge_chain(n->cond, ctx);
        return;
    case ND_ARROW_L:
        // 矢印 append の格納側は、容器を読む出現でもある（step 148）
        unused_mark_read(ctx, n->left_child);
        undef_judge_target_inner(n->left_child, ctx);
        undef_judge_chain(n->right_child, ctx);
        return;
    case ND_ARROW_R:
        undef_judge_chain(n->left_child, ctx);
        // 取り出し側の格納先は書き込み（step 148）
        unused_mark_write(ctx, n->right_child);
        undef_judge_target_inner(n->right_child, ctx);
        return;
    default:
        break;
    }
    undef_depth++;
    undef_judge_chain(n->left_child, ctx);
    undef_judge_chain(n->right_child, ctx);
    undef_judge_chain(n->cond, ctx);
    undef_judge_chain(n->then, ctx);
    undef_judge_chain(n->els, ctx);
    undef_judge_chain(n->init, ctx);
    undef_judge_chain(n->inc, ctx);
    undef_judge_chain(n->body, ctx);
    undef_judge_chain(n->args, ctx);
    // print の名前つき引数（step 151）: collect 側と同じ方針で、
    // 組み込み print では値の読みだけを数える。名前つき引数の形
    // でない要素（後に置かれた位置引数）は式そのものとして判定する
    if (n->named_args) {
        if (undef_print_shadowed) {
            undef_judge_chain(n->named_args, ctx);
        } else {
            for (Node* na = n->named_args; na; na = na->next) {
                if (undef_named_shape(na)) {
                    undef_judge_chain(na->right_child, ctx);
                } else {
                    undef_judge_node(na, ctx);
                }
            }
        }
    }
    undef_depth--;
}

static void undef_judge_chain(Node* n, UndefCtx* ctx) {
    for (Node* c = n; c; c = c->next) {
        undef_judge_node(c, ctx);
    }
}

// 診断の子プロセス用エントリ: パース直後の木（user_prog）から
// 未定義の読みを集める。第1段で全関数の束縛を集めてから、第2段で
// 文脈ごとに判定する（ラムダの文脈は第1段で作られたものを引く）
static void undef_analyze(Function* user_prog, const char* text) {
    sem_src = text;
    sem_src_len = (long)strlen(text);
    undef_use_count = 0;
    undef_ctxs = NULL;
    undef_gname_count = 0;
    undef_depth = 0;
    undef_synthetic_unpack_count = 0;
    unused_binds = NULL;
    undef_print_shadowed = false;
    for (Function* f = user_prog; f; f = f->next) {
        if (f->name && f->len == 5 && !memcmp(f->name, "print", 5)) {
            undef_print_shadowed = true;
        }
    }
    // 型検査側（check_funcall）のシャドウ判定と条件を揃える:
    // 関数だけでなく、クラス `print` の定義でも組み込み print は
    // シャドウされる
    if (find_class("print", 5)) {
        undef_print_shadowed = true;
    }
    // 引数名の控え（捕捉の照合用）。定義位置への意味トークンも
    // 集まるが、この子プロセスでは使わない
    sem_collect_defs(user_prog);
    for (Function* f = user_prog; f; f = f->next) {
        if (f->is_lambda) {
            continue;
        }
        UndefCtx* ctx = undef_ctx_new(f, NULL);
        undef_collect_chain(f->body, ctx);
    }
    for (UndefCtx* c = undef_ctxs; c; c = c->next_all) {
        undef_depth = 0;
        undef_judge_chain(c->fn->body, c);
    }
}

// 集めた未定義の読みを、型検査由来の診断（error_diags）と突き合わ
// せて、漏れている分だけを結果へ足す。step 79 が同じ位置に
// 「は定義されていません」を出していれば、そちらを正とする
static void undef_merge(CheckResult* res, const char* text) {
    for (long i = 0; i < undef_use_count; i++) {
        UndefUse* u = &undef_uses[i];
        bool covered = false;
        for (int j = 0; j < error_diag_count; j++) {
            ErrorDiag* d = &error_diags[j];
            if (d->has_pos && d->src == text && d->start == u->start
                    && strstr(d->message, "は定義されていません")) {
                covered = true;
                break;
            }
        }
        if (covered) {
            continue;
        }
        OneDiag od;
        memset(&od, 0, sizeof(od));
        od.severity = 1;
        snprintf(od.message, sizeof(od.message), "変数`%.*s`は定義されていません",
                 u->name_len, u->name);
        offset_to_pos(text, u->start, &od.start_line, &od.start_char);
        offset_to_pos(text, u->end, &od.end_line, &od.end_char);
        bool dup = false;
        for (int j = 0; j < res->count; j++) {
            OneDiag* e = &res->diags[j];
            if (e->start_line == od.start_line && e->start_char == od.start_char
                    && e->end_line == od.end_line && e->end_char == od.end_char
                    && !strcmp(e->message, od.message)) {
                dup = true;
                break;
            }
        }
        if (!dup && res->count < ERROR_DIAG_MAX) {
            res->diags[res->count++] = od;
        }
    }
}

// 未使用変数の警告（step 148）: undef_analyze が記録した束縛のうち、
// 読みが一度も無いもの（ループ変数は本体での代入でも使用とみなす）
// を、最初の束縛位置へ severity Warning の診断として追加する
static void unused_merge(CheckResult* res, const char* text) {
    long n = 0;
    for (UnusedBind* b = unused_binds; b; b = b->next) {
        n++;
    }
    if (n == 0) {
        return;
    }
    UnusedBind** arr = malloc((size_t)n * sizeof(UnusedBind*));
    long i = 0;
    for (UnusedBind* b = unused_binds; b; b = b->next) {
        arr[i++] = b;
    }
    // 記録は新しい順に積まれているため、開始位置の昇順に並べ替えて
    // ソース順に出す（件数は小さいので単純な選択ソートで足りる）
    for (long a = 0; a < n; a++) {
        for (long c = a + 1; c < n; c++) {
            if (arr[c]->start < arr[a]->start) {
                UnusedBind* tmp = arr[a];
                arr[a] = arr[c];
                arr[c] = tmp;
            }
        }
    }
    for (long k = 0; k < n; k++) {
        UnusedBind* b = arr[k];
        if (b->read || (b->is_loop && b->written)) {
            continue;
        }
        OneDiag od;
        memset(&od, 0, sizeof(od));
        od.severity = 2;
        snprintf(od.message, sizeof(od.message), "変数`%.*s`は使われていません",
                 b->name_len, b->name);
        offset_to_pos(text, b->start, &od.start_line, &od.start_char);
        offset_to_pos(text, b->end, &od.end_line, &od.end_char);
        bool dup = false;
        for (int j = 0; j < res->count; j++) {
            OneDiag* e = &res->diags[j];
            if (e->start_line == od.start_line && e->start_char == od.start_char
                    && e->end_line == od.end_line && e->end_char == od.end_char
                    && !strcmp(e->message, od.message)) {
                dup = true;
                break;
            }
        }
        if (!dup && res->count < ERROR_DIAG_MAX) {
            res->diags[res->count++] = od;
        }
    }
    free(arr);
}

// textDocument/semanticTokens/full の result JSON を作る（malloc 済み）
static char* semantic_tokens_result(const char* uri) {
    Buf b = {0};
    buf_adds(&b, "{\"data\":[");
    Doc* doc = uri ? find_doc(uri) : NULL;
    if (doc) {
        int fds[2];
        if (pipe(fds) == 0) {
            pid_t pid = fork();
            if (pid == 0) {
                close(fds[0]);
                run_semantic_child(doc->text, fds[1], uri_is_prelude(doc->uri));
                _exit(1);
            }
            if (pid > 0) {
                close(fds[1]);
                // EOF まで読む（子は書きながら進むので詰まらない）。
                // レコードは可変長なので、完全な分だけを使う
                char* raw = NULL;
                long raw_len = 0, raw_cap = 0;
                char chunk[16384];
                ssize_t n;
                while ((n = read(fds[0], chunk, sizeof(chunk))) > 0) {
                    if (raw_len + n > raw_cap) {
                        raw_cap = (raw_len + n) * 2 + 64;
                        raw = realloc(raw, (size_t)raw_cap);
                    }
                    memcpy(raw + raw_len, chunk, (size_t)n);
                    raw_len += n;
                }
                close(fds[0]);
                int status;
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
                    // シグナルで中断されたら待ち直す
                }
                long count = 0;
                if (raw && raw_len >= (long)sizeof(int64_t)) {
                    int64_t c;
                    memcpy(&c, raw, sizeof(c));
                    long avail = (raw_len - (long)sizeof(int64_t)) / (long)sizeof(SemWire);
                    count = c < avail ? (long)c : avail;
                    if (count < 0) {
                        count = 0;
                    }
                }
                const char* text = doc->text;
                long text_len = (long)strlen(text);
                bool utf16 = !client_prefers_utf8;
                long cur = 0;
                long line = 0;
                long line_start = 0;
                long prev_line = 0, prev_char = 0;
                bool first = true;
                for (long i = 0; i < count; i++) {
                    SemWire w;
                    memcpy(&w, raw + sizeof(int64_t) + (size_t)i * sizeof(SemWire), sizeof(w));
                    if (w.offset < 0 || w.len <= 0 || w.offset + w.len > text_len) {
                        continue;
                    }
                    while (cur < w.offset) {
                        if (text[cur] == '\n') {
                            line++;
                            line_start = cur + 1;
                        }
                        cur++;
                    }
                    long start_char = sem_col_units(text, line_start, w.offset, utf16);
                    long tok_len = sem_col_units(text, w.offset, w.offset + w.len, utf16);
                    long dline = line - prev_line;
                    long dchar = (dline == 0) ? start_char - prev_char : start_char;
                    if (!first) {
                        buf_adds(&b, ",");
                    }
                    first = false;
                    buf_addf(&b, "%ld,%ld,%ld,%d,%d", dline, dchar, tok_len, (int)w.type, (int)w.mods);
                    prev_line = line;
                    prev_char = start_char;
                }
                free(raw);
            } else {
                close(fds[0]);
                close(fds[1]);
            }
        }
    }
    buf_adds(&b, "]}");
    if (!b.data) {
        return strdup("{\"data\":[]}");
    }
    return b.data;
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
    while ((body = read_message(&reader)) != NULL) {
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
            buf_adds(&b, "{\"capabilities\":{\"textDocumentSync\":1,"
                           "\"semanticTokensProvider\":{\"legend\":{"
                           "\"tokenTypes\":[\"class\",\"type\",\"function\",\"method\",\"parameter\",\"variable\",\"property\",\"comment\"],"
                           "\"tokenModifiers\":[\"declaration\",\"selfRef\"]},\"full\":true}");
            if (utf8) {
                buf_adds(&b, ",\"positionEncoding\":\"utf-8\"");
            }
            buf_adds(&b, "},\"serverInfo\":{\"name\":\"spell-lsp\",\"version\":\"0.1.0\"}}");
            respond_result(id, b.data);
            free(b.data);
        } else if (!strcmp(method, "textDocument/semanticTokens/full")) {
            if (id) {
                Json* params = json_obj_get(msg, "params");
                Json* td = json_obj_get(params, "textDocument");
                const char* uri = json_str(json_obj_get(td, "uri"));
                char* result = semantic_tokens_result(uri);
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
                publish_diagnostics(doc);
            }
        } else if (!strcmp(method, "textDocument/didChange")) {
            Json* params = json_obj_get(msg, "params");
            Json* td = json_obj_get(params, "textDocument");
            const char* uri = json_str(json_obj_get(td, "uri"));
            Json* version = json_obj_get(td, "version");
            Json* changes = json_obj_get(params, "contentChanges");
            Json* first = json_arr_get(changes, 0);
            const char* text = json_str(json_obj_get(first, "text"));
            if (uri && text) {
                Doc* doc = open_doc(uri, text, version ? (long)version->num : 0);
                publish_diagnostics(doc);
            }
        } else if (!strcmp(method, "textDocument/didClose")) {
            Json* params = json_obj_get(msg, "params");
            Json* td = json_obj_get(params, "textDocument");
            const char* uri = json_str(json_obj_get(td, "uri"));
            if (uri) {
                publish_empty_diagnostics(uri);
                close_doc(uri);
            }
        } else if (id) {
            respond_error(id, -32601, "対応していないメソッドです");
        }
        json_free(msg);
    }
    return 0;
}
