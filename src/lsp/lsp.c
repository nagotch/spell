// spell の言語サーバー（LSP）。診断（publishDiagnostics）、意味ハイライト
// （semantic tokens）、ホバー、補完、シグネチャヘルプに対応する。
// stdio で JSON-RPC を話し、didOpen / didChange のたびに全文を
// チェックして診断を push する。
//
// 解析は fork した子プロセスで1回使い切りにする（lsp_analyze.c）。
// コンパイラ本体はグローバル状態を積み上げる一回限りの設計で、プロセス内に
// 状態を残したまま再チェックすると前回の定義が残ってしまうため。
// 親は結果を文書の版ごとに持ち、意味トークンとホバーにはそこから答える。
#define _POSIX_C_SOURCE 200809L
#include "lsp_diagnostics.h"
#include "lsp_internal.h"
#include <unistd.h>
#include <strings.h>
#include <errno.h>
#include <poll.h>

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
void lsp_add_json_string(Buf* b, const char* s) {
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
        lsp_add_json_string(b, id->str);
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

// 次のメッセージの一部が、すでに読み込み済みか、wait_ms 以内に読めるようになるか
static bool reader_pending(const Reader* r, int wait_ms) {
    if (r->pos < r->len) {
        return true;
    }
    struct pollfd pfd = { STDIN_FILENO, POLLIN, 0 };
    return poll(&pfd, 1, wait_ms) > 0;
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
    LspAnalysis analysis; // いまの本文の解析結果（本文が変わると捨てる）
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
        memset(&doc->analysis, 0, sizeof(doc->analysis));
    }
    lsp_analysis_free(&doc->analysis);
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
            lsp_analysis_free(&docs[i].analysis);
            docs[i] = docs[--doc_count];
            return;
        }
    }
}

// ===== 診断の送信 =====

// initialize で交渉した結果: true なら列は UTF-8（バイト）
// 単位、false なら LSP 標準の UTF-16 単位
static bool client_prefers_utf8;
static bool client_supports_parameter_offsets;
static bool client_hierarchical_symbols;
static bool client_refreshes_hints; // workspace/inlayHint/refresh に対応している

// インレイヒントの表示。`rw` で渡る実引数は既定で出し、推論型は既定で出さない
static bool hint_rw = true;
static bool hint_types = false;

// {"inlayHints": {"rwArguments": bool, "types": bool}} を読む。変わったら true
static bool apply_settings(Json* settings) {
    Json* hints = json_obj_get(settings, "inlayHints");
    bool before_rw = hint_rw, before_types = hint_types;
    Json* rw = json_obj_get(hints, "rwArguments");
    Json* types = json_obj_get(hints, "types");
    if (rw && rw->type == J_BOOL) {
        hint_rw = rw->boolean;
    }
    if (types && types->type == J_BOOL) {
        hint_types = types->boolean;
    }
    return before_rw != hint_rw || before_types != hint_types;
}

// position の指すバイト位置。本文の外は -1
static long position_offset(const char* text, Json* position) {
    Json* line = json_obj_get(position, "line");
    Json* column = json_obj_get(position, "character");
    long len = (long)strlen(text);
    if (!line || !column || line->type != J_NUM || column->type != J_NUM
            || line->num < 0 || column->num < 0 || line->num > len || column->num > len) {
        return -1;
    }
    return lsp_pos_to_offset(text, (long)line->num, (long)column->num, client_prefers_utf8);
}

// 範囲の端の位置。行末を越える列は行末へ、本文の外の行は本文の末尾へ寄せる
static long range_offset(const char* text, Json* position, long fallback) {
    Json* line = json_obj_get(position, "line");
    Json* column = json_obj_get(position, "character");
    if (!line || !column || line->type != J_NUM || column->type != J_NUM
            || line->num < 0 || column->num < 0) {
        return fallback;
    }
    long off = 0;
    for (double l = 0; l < line->num; l++) {
        while (text[off] && text[off] != '\n') {
            off++;
        }
        if (!text[off]) {
            return off;
        }
        off++;
    }
    long units = 0;
    while (text[off] && text[off] != '\n' && units < column->num) {
        long step = utf8_seq_len(text + off);
        units += client_prefers_utf8 ? step : step == 4 ? 2 : 1;
        off += step;
    }
    return off;
}

// context.only が quickfix を除いていないか
static bool wants_quickfix(Json* only) {
    if (!only || only->type != J_ARR) {
        return true;
    }
    for (int i = 0; i < only->count; i++) {
        const char* kind = json_str(only->items[i]);
        if (kind && (!*kind || !strcmp(kind, "quickfix"))) {
            return true;
        }
    }
    return false;
}

// 要求の対象の文書。無ければ NULL
static Doc* request_doc(Json* msg) {
    Json* params = json_obj_get(msg, "params");
    const char* uri = json_str(json_obj_get(json_obj_get(params, "textDocument"), "uri"));
    return uri ? find_doc(uri) : NULL;
}

// 文書を解析し、結果を doc に持たせる。診断は r へ返す
static void analyze_doc(Doc* doc, CheckResult* r) {
    LspDocInfo info = {0};
    lsp_doc_info(doc->uri, &info);
    lsp_analyze(doc->text, &info, r, &doc->analysis);
}

// 解析済みでなければ解析する
static const LspAnalysis* doc_analysis(Doc* doc) {
    if (!doc->analysis.valid) {
        static CheckResult unused;
        analyze_doc(doc, &unused);
    }
    return &doc->analysis;
}

static void publish_diagnostics(Doc* doc) {
    static CheckResult r;
    analyze_doc(doc, &r);
    Buf b = {0};
    buf_adds(&b, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":");
    lsp_add_json_string(&b, doc->uri);
    buf_addf(&b, ",\"version\":%ld,\"diagnostics\":[", doc->version);
    for (int i = 0; i < r.count; i++) {
        OneDiag* d = &r.diags[i];
        if (i > 0) {
            buf_adds(&b, ",");
        }
        // 範囲は、交渉したエンコーディング（UTF-8 / UTF-16）の列へ変換する
        lsp_add_diagnostic(&b, doc->text, d, client_prefers_utf8);
    }
    buf_adds(&b, "]}}");
    send_message(b.data);
    free(b.data);
}

static void publish_empty_diagnostics(const char* uri) {
    Buf b = {0};
    buf_adds(&b, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":");
    lsp_add_json_string(&b, uri);
    buf_adds(&b, ",\"diagnostics\":[]}}");
    send_message(b.data);
    free(b.data);
}

// 編集で溜まった診断を送る。同じ文書への連続した編集は本文だけを更新して
// おき、ここで最新の版を 1 回だけ解析する
// 編集の後、診断の解析を始める前に次のメッセージを待つ時間。補完や
// シグネチャヘルプは編集の直後に来るので、解析に待たされないようにする
#define FLUSH_GRACE_MS 10

static bool has_dirty_docs(void) {
    for (int i = 0; i < doc_count; i++) {
        if (docs[i].dirty) {
            return true;
        }
    }
    return false;
}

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
    lsp_add_json_string(&b, message);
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
        if (has_dirty_docs() && !reader_pending(&reader, FLUSH_GRACE_MS)) {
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
        // 溜まっていた診断を送って順序を保つ。補完とシグネチャヘルプは
        // 打鍵の直後に来て解析結果を使わないので、先に答える
        if (strcmp(method, "textDocument/didOpen") && strcmp(method, "textDocument/didChange")
                && strcmp(method, "textDocument/completion")
                && strcmp(method, "textDocument/signatureHelp")
                && strcmp(method, "textDocument/documentSymbol")) {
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
            Json* signature_help = json_obj_get(json_obj_get(caps, "textDocument"), "signatureHelp");
            Json* signature = json_obj_get(signature_help, "signatureInformation");
            Json* offsets = json_obj_get(json_obj_get(signature, "parameterInformation"), "labelOffsetSupport");
            client_supports_parameter_offsets = offsets && offsets->type == J_BOOL && offsets->boolean;
            Json* symbols = json_obj_get(json_obj_get(caps, "textDocument"), "documentSymbol");
            Json* tree = json_obj_get(symbols, "hierarchicalDocumentSymbolSupport");
            client_hierarchical_symbols = tree && tree->type == J_BOOL && tree->boolean;
            Json* workspace = json_obj_get(caps, "workspace");
            Json* refresh = json_obj_get(json_obj_get(workspace, "inlayHint"), "refreshSupport");
            client_refreshes_hints = refresh && refresh->type == J_BOOL && refresh->boolean;
            apply_settings(json_obj_get(params, "initializationOptions"));
            Buf b = {0};
            buf_adds(&b, "{\"capabilities\":{\"textDocumentSync\":1,\"hoverProvider\":true,"
                     "\"completionProvider\":{\"triggerCharacters\":[\".\"]},"
                     "\"signatureHelpProvider\":{\"triggerCharacters\":[\"(\",\",\"]},"
                     "\"inlayHintProvider\":true,"
                     "\"codeActionProvider\":{\"codeActionKinds\":[\"quickfix\"]},"
                     "\"codeLensProvider\":{\"resolveProvider\":false},"
                     "\"definitionProvider\":true,\"documentHighlightProvider\":true,"
                     "\"referencesProvider\":true,\"documentSymbolProvider\":true,\"renameProvider\":{\"prepareProvider\":true},"
                     "\"executeCommandProvider\":{\"commands\":[\"" LSP_SHOW_COMPLEXITY "\"]},");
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
                Doc* doc = uri ? find_doc(uri) : NULL;
                bool valid_position = doc && line && column
                    && line->type == J_NUM && column->type == J_NUM
                    && line->num >= 0 && column->num >= 0
                    && line->num <= strlen(doc->text) && column->num <= strlen(doc->text);
                long start = 0, end = 0;
                const char* hover = valid_position ? lsp_hover_lookup(doc_analysis(doc), doc->text,
                    (long)line->num, (long)column->num, client_prefers_utf8, &start, &end) : NULL;
                if (hover) {
                    Buf b = {0};
                    buf_adds(&b, "{\"contents\":{\"kind\":\"markdown\",\"value\":");
                    lsp_add_json_string(&b, hover);
                    long start_line, start_char, end_line, end_char;
                    lsp_offset_to_pos(doc->text, start, client_prefers_utf8, &start_line, &start_char);
                    lsp_offset_to_pos(doc->text, end, client_prefers_utf8, &end_line, &end_char);
                    buf_addf(&b, "},\"range\":{\"start\":{\"line\":%ld,\"character\":%ld},"
                             "\"end\":{\"line\":%ld,\"character\":%ld}}}",
                             start_line, start_char, end_line, end_char);
                    respond_result(id, b.data);
                    free(b.data);
                } else respond_result(id, "null");
            }
        } else if (!strcmp(method, "textDocument/completion")
                || !strcmp(method, "textDocument/signatureHelp")) {
            if (id) {
                bool completion = !strcmp(method, "textDocument/completion");
                Json* params = json_obj_get(msg, "params");
                const char* uri = json_str(json_obj_get(json_obj_get(params, "textDocument"), "uri"));
                Json* position = json_obj_get(params, "position");
                Json* line = json_obj_get(position, "line");
                Json* column = json_obj_get(position, "character");
                const Doc* doc = uri ? find_doc(uri) : NULL;
                long off = doc && line && column && line->type == J_NUM && column->type == J_NUM
                        && line->num >= 0 && column->num >= 0
                        && line->num <= strlen(doc->text) && column->num <= strlen(doc->text)
                    ? lsp_pos_to_offset(doc->text, (long)line->num, (long)column->num, client_prefers_utf8)
                    : -1;
                if (off < 0) {
                    respond_result(id, "null");
                } else {
                    LspDocInfo info = {0};
                    lsp_doc_info(doc->uri, &info);
                    char* result = completion
                        ? lsp_completion(doc->text, off, &info, client_prefers_utf8)
                        : lsp_signature_help(doc->text, off, &info, client_supports_parameter_offsets);
                    respond_result(id, result);
                    free(result);
                }
            }
        } else if (!strcmp(method, "textDocument/semanticTokens/full")) {
            if (id) {
                Json* params = json_obj_get(msg, "params");
                Json* td = json_obj_get(params, "textDocument");
                const char* uri = json_str(json_obj_get(td, "uri"));
                Doc* doc = uri ? find_doc(uri) : NULL;
                const LspAnalysis* a = doc ? doc_analysis(doc) : NULL;
                char* result = lsp_semantic_tokens_result(doc ? doc->text : NULL,
                        a ? a->tokens : NULL, a ? a->ntokens : 0, client_prefers_utf8);
                respond_result(id, result);
                free(result);
            }
        } else if (!strcmp(method, "textDocument/documentSymbol")) {
            if (id) {
                Doc* doc = request_doc(msg);
                if (!doc) {
                    respond_result(id, "null");
                } else {
                    char* result = lsp_document_symbols(doc->text, doc->uri, client_prefers_utf8,
                                                        client_hierarchical_symbols);
                    respond_result(id, result);
                    free(result);
                }
            }
        } else if (!strcmp(method, "textDocument/inlayHint")) {
            if (id) {
                Doc* doc = request_doc(msg);
                if (!doc) {
                    respond_result(id, "null");
                } else {
                    Json* range = json_obj_get(json_obj_get(msg, "params"), "range");
                    long len = (long)strlen(doc->text);
                    long start = range_offset(doc->text, json_obj_get(range, "start"), 0);
                    long end = range_offset(doc->text, json_obj_get(range, "end"), len);
                    char* result = lsp_inlay_hints(doc->text, doc_analysis(doc), start, end,
                                                   client_prefers_utf8, hint_rw, hint_types);
                    respond_result(id, result);
                    free(result);
                }
            }
        } else if (!strcmp(method, "textDocument/codeAction")) {
            if (id) {
                Doc* doc = request_doc(msg);
                Json* params = json_obj_get(msg, "params");
                Json* range = json_obj_get(params, "range");
                Json* context = json_obj_get(params, "context");
                if (!doc || !wants_quickfix(json_obj_get(context, "only"))) {
                    respond_result(id, "[]");
                } else {
                    long len = (long)strlen(doc->text);
                    long start = range_offset(doc->text, json_obj_get(range, "start"), 0);
                    long end = range_offset(doc->text, json_obj_get(range, "end"), len);
                    Json* diags = json_obj_get(context, "diagnostics");
                    long chosen[ERROR_DIAG_MAX][2];
                    int nchosen = 0;
                    for (int i = 0; diags && diags->type == J_ARR && i < diags->count
                            && nchosen < ERROR_DIAG_MAX; i++) {
                        Json* r = json_obj_get(diags->items[i], "range");
                        chosen[nchosen][0] = range_offset(doc->text, json_obj_get(r, "start"), -1);
                        chosen[nchosen][1] = range_offset(doc->text, json_obj_get(r, "end"), -1);
                        nchosen++;
                    }
                    char* result = lsp_code_actions(doc->text, doc_analysis(doc), doc->uri, start, end,
                                                    (const long (*)[2])chosen, nchosen,
                                                    client_prefers_utf8);
                    respond_result(id, result);
                    free(result);
                }
            }
        } else if (!strcmp(method, "textDocument/definition")
                || !strcmp(method, "textDocument/documentHighlight")
                || !strcmp(method, "textDocument/references")
                || !strcmp(method, "textDocument/prepareRename")
                || !strcmp(method, "textDocument/rename")) {
            if (id) {
                Doc* doc = request_doc(msg);
                Json* params = json_obj_get(msg, "params");
                long off = doc ? position_offset(doc->text, json_obj_get(params, "position")) : -1;
                char error[512] = "";
                char* result = NULL;
                if (off >= 0) {
                    const LspAnalysis* a = doc_analysis(doc);
                    if (!strcmp(method, "textDocument/definition")) {
                        result = lsp_definition(doc->text, a, doc->uri, off, client_prefers_utf8);
                    } else if (!strcmp(method, "textDocument/documentHighlight")) {
                        result = lsp_document_highlight(doc->text, a, off, client_prefers_utf8);
                    } else if (!strcmp(method, "textDocument/references")) {
                        Json* wanted = json_obj_get(json_obj_get(params, "context"), "includeDeclaration");
                        result = lsp_references(doc->text, a, doc->uri, off,
                                                wanted && wanted->boolean, client_prefers_utf8);
                    } else if (!strcmp(method, "textDocument/prepareRename")) {
                        result = lsp_prepare_rename(doc->text, a, off, client_prefers_utf8,
                                                    error, sizeof(error));
                    } else {
                        const char* name = json_str(json_obj_get(params, "newName"));
                        LspDocInfo info = {0};
                        lsp_doc_info(doc->uri, &info);
                        result = lsp_rename(doc->text, a, &info, doc->uri, off, name ? name : "",
                                            client_prefers_utf8, error, sizeof(error));
                    }
                }
                if (error[0]) {
                    respond_error(id, -32803, error); // RequestFailed
                } else {
                    respond_result(id, result ? result : "null");
                }
                free(result);
            }
        } else if (!strcmp(method, "textDocument/codeLens")) {
            if (id) {
                Doc* doc = request_doc(msg);
                if (!doc) {
                    respond_result(id, "[]");
                } else {
                    char* result = lsp_code_lenses(doc->text, doc_analysis(doc), doc->uri,
                                                   client_prefers_utf8);
                    respond_result(id, result);
                    free(result);
                }
            }
        } else if (!strcmp(method, "workspace/executeCommand")) {
            Json* params = json_obj_get(msg, "params");
            const char* command = json_str(json_obj_get(params, "command"));
            const char* detail = json_str(json_arr_get(json_obj_get(params, "arguments"), 2));
            if (command && !strcmp(command, LSP_SHOW_COMPLEXITY) && detail) {
                Buf b = {0};
                buf_adds(&b, "{\"jsonrpc\":\"2.0\",\"method\":\"window/showMessage\","
                             "\"params\":{\"type\":3,\"message\":");
                lsp_add_json_string(&b, detail);
                buf_adds(&b, "}}");
                send_message(b.data);
                free(b.data);
                if (id) {
                    respond_result(id, "null");
                }
            } else if (id) {
                respond_error(id, -32602, "対応していないコマンドです");
            }
        } else if (!strcmp(method, "workspace/didChangeConfiguration")) {
            Json* settings = json_obj_get(json_obj_get(msg, "params"), "settings");
            // 設定は直に、またはサーバー名の下に入ってくる
            Json* nested = json_obj_get(settings, "spell");
            if (!nested) {
                nested = json_obj_get(settings, "spell-lsp");
            }
            if (apply_settings(nested ? nested : settings) && client_refreshes_hints) {
                send_message("{\"jsonrpc\":\"2.0\",\"id\":\"spell-lsp-refresh\","
                             "\"method\":\"workspace/inlayHint/refresh\"}");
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
