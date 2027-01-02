#ifndef LSP_INTERNAL_H
#define LSP_INTERNAL_H

#include "spell.h"

typedef struct {
    char* data;
    long len;
    long cap;
} Buf;

static inline void buf_addn(Buf* b, const char* s, long n) {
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

static inline void buf_adds(Buf* b, const char* s) {
    buf_addn(b, s, (long)strlen(s));
}

static inline void buf_addf(Buf* b, const char* fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    buf_adds(b, tmp);
}

// バイト範囲 [start, end) の列幅を、交渉したエンコーディングの単位で数える。
// utf8 が true なら UTF-8（バイト）単位、false なら LSP 標準の UTF-16 単位
static inline long lsp_col_units(const char* text, long start, long end, bool utf8) {
    if (utf8) {
        return end - start;
    }
    long units = 0;
    long i = start;
    while (i < end) {
        long step = utf8_seq_len(text + i);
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

// バイトオフセットを行・列（0始まり）へ。列は交渉したエンコーディングの単位
static inline void lsp_offset_to_pos(const char* text, long off, bool utf8, long* line, long* ch) {
    long l = 0;
    long line_start = 0;
    for (long i = 0; i < off && text[i]; i++) {
        if (text[i] == '\n') {
            l++;
            line_start = i + 1;
        }
    }
    *line = l;
    *ch = lsp_col_units(text, line_start, off, utf8);
}

// 解析用の子プロセス（lsp_child.c）。fn は子の中で呼ばれ、結果を out_fd へ書いて戻る
// （呼び出し側が _exit する）。結果は呼び出し側で free する。
typedef void (*LspChildFn)(const void* arg, int out_fd);
enum { LSP_CHILD_OK, LSP_CHILD_TIMEOUT, LSP_CHILD_CRASH, LSP_CHILD_ERROR };
typedef struct {
    int status;   // LSP_CHILD_*。TIMEOUT / CRASH でも、それまでに書かれた分は data にある
    char* data;
    long len;
} LspChildResult;
LspChildResult lsp_run_child(LspChildFn fn, const void* arg);
long lsp_child_timeout_ms(void);

// 文書の素性。URI から決まり、文書をどう読み込むかを左右する
typedef struct {
    bool has_path;        // file: の URI から実パスを復元できた
    char path[4096];      // 復元した実パス
    bool is_prelude;      // prelude.sp 自身
    char std_module[64];  // 標準ライブラリのモジュール名（"std.core" 等）。無ければ空
} LspDocInfo;

void lsp_doc_info(const char* uri, LspDocInfo* info);
bool lsp_uri_to_path(const char* uri, char* out, size_t size);
// prelude.sp や標準モジュール自身か（公開グローバルの未使用警告などを省く対象）
bool lsp_doc_is_library(const LspDocInfo* info);
// 文書を読み込み、文書を含む全体のリストを返す。*user に文書由来の先頭を返す。
// 内部エラーは error_capture の longjmp で抜ける
Function* lsp_load_document(char* text, const LspDocInfo* info, Function** user);

// 意味トークンの種類（lsp_semantic.c の legend と同じ並び）と修飾子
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

// 意味トークン 1 個。解析用の子から親へもこの形のまま渡す
typedef struct {
    long offset; // ユーザー文書内のバイトオフセット
    long len;    // バイト長
    int type;    // ST_*
    int mods;    // SM_* のビット
} LspSemToken;

// シンボル表の 1 件: 識別子の出現 [start, end) と、表示テキストの番号
typedef struct {
    long start;
    long end;
    long text;
} LspSymbol;

// ===== 識別子の表（lsp_nav.c が作り、lsp_features.c が使う） =====

// 識別子の出現 1 件。[start, end) は文書内のバイト位置
typedef struct {
    long start;
    long end;
    int32_t sym;   // 解決先（LspDef の番号）
    int32_t flags; // LSP_OCC_*
} LspOcc;
enum {
    LSP_OCC_DECL = 1,  // 束縛・定義の位置
    LSP_OCC_WRITE = 2, // 書き込み
};

enum {
    LSP_SYM_VARIABLE,
    LSP_SYM_PARAMETER,
    LSP_SYM_FUNCTION,
    LSP_SYM_METHOD,
    LSP_SYM_FIELD,
    LSP_SYM_CLASS,
    LSP_SYM_TYPE,
};

// 改名できない理由
enum {
    LSP_KEEP_NONE,       // 改名できる
    LSP_KEEP_LIBRARY,    // 標準ライブラリ・prelude の定義
    LSP_KEEP_OTHER_FILE, // import した別のファイルの定義
    LSP_KEEP_SPECIAL,    // main・self・__init__ など、名前に意味がある
};

// 解決先 1 件。定義が文書内なら def_start、文書の外なら file と行・列を持つ
typedef struct {
    int32_t kind; // LSP_SYM_*
    int32_t keep; // LSP_KEEP_*
    int32_t file; // 定義のあるファイルの番号。文書内や定義が無ければ -1
    int32_t pad;
    long def_start; // 文書内の定義の位置。無ければ -1
    long line;      // 外部の定義の行（0 始まり）と、列・幅（UTF-8 / UTF-16 単位）
    long col8, col16, len8, len16;
} LspDef;

enum {
    LSP_HINT_RW,     // `rw` で渡る実引数
    LSP_HINT_TYPE,   // 束縛・引数の推論型
    LSP_HINT_RETURN, // 定義の推論した戻り値型
};
enum {
    LSP_PAD_RIGHT = 1, // ヒントの後ろに空白を空ける
};
typedef struct {
    long offset;
    int32_t kind;
    int32_t pad; // LSP_PAD_*
    char label[120];
} LspHint;

// 関数の定義ごとの計算量。[start, end) は関数名の位置
typedef struct {
    long start;
    long end;
    char* title;  // `最悪 O(...)` などの要約
    char* detail; // 内訳を含む報告の全文
} LspLens;

// 文書 1 版ぶんの解析結果（親が版ごとに持つ）
typedef struct {
    bool valid;
    struct OneDiag* diags; // 送った診断と修正案
    int ndiags;
    LspOcc* occs; // 開始位置の順
    long noccs;
    LspDef* defs;
    long ndefs;
    char** files; // 文書の外の定義があるファイル
    long nfiles;
    LspHint* hints;
    long nhints;
    LspLens* lenses;
    long nlenses;
    LspSemToken* tokens;
    long ntokens;
    LspSymbol* symbols;
    long nsymbols;
    char** texts;
    long ntexts;
} LspAnalysis;

void lsp_analysis_free(LspAnalysis* a);

// 子の出力の区切りの種類
enum {
    LSP_SEC_DIAGNOSTICS = 1,
    LSP_SEC_TOKENS,
    LSP_SEC_TEXT,
    LSP_SEC_SYMBOLS,
    LSP_SEC_APPEND, // 先に書いたテキストへの追記
    LSP_SEC_FILE,
    LSP_SEC_DEFS,
    LSP_SEC_OCCS,
    LSP_SEC_HINTS,
    LSP_SEC_LENS, // 名前の範囲（int64 × 2）、要約、NUL、内訳
};
void lsp_write_section(int fd, int tag, const void* data, long len);

// 本文の行頭の表。位置を何度も行・列へ直すので、要求ごとに 1 回作る
// （lsp_features.c）。starts は呼び出し側が解放する
typedef struct {
    const char* text;
    long len;
    long* starts;
    long lines;
    bool utf8;
} LineIndex;
LineIndex lsp_line_index(const char* text, bool utf8);
void lsp_add_range(Buf* b, const LineIndex* ix, long start, long end);

// ドキュメントシンボル（lsp_outline.c）。解析を待たず本文だけから作る。
// hierarchical でなければ SymbolInformation の平らな並びにする
char* lsp_document_symbols(const char* text, const char* uri, bool utf8, bool hierarchical);

// 本文の字句状態（lsp_lex.c）
#define LSP_LEX_MAX 128
typedef struct {
    int depth;             // 開いている括弧と f-string の数
    long open[LSP_LEX_MAX]; // それぞれの開始位置
    // '(' '[' '{'、f-string の式の '$'、f-string の地の文は引用符
    char kind[LSP_LEX_MAX];
    bool in_literal;       // 走査の終端が文字列かコメントの中
} LspLexState;
// [0, upto) を走査する。code があれば、コードのバイトに 1 を書く
void lsp_lex(const char* text, long upto, char* code, LspLexState* st);
// i が `#[doc(` の引数の三重引用符の開きなら閉じの直後（閉じていなければ
// 本文の末尾）、それ以外は 0
long lsp_doc_triple_end(const char* text, long i);

// 意味トークンの収集（子プロセス側。lsp_semantic.c）
void lsp_sem_begin(const char* text);
void lsp_sem_collect_defs(Function* user_prog);
void lsp_sem_collect_pre(Function* user_prog);
void lsp_sem_collect_uses(Function* user_prog);
const LspSemToken* lsp_sem_finalize(long* count);
// 診断側も引数名の収集にセマンティックトークンの定義走査を使う。
void lsp_check_variable_diagnostics(Function* user_prog, const char* text, bool is_prelude);

// 識別子の表の収集（子プロセス側。lsp_nav.c）。束縛と変数は型検査で
// 書き換わる前に集め、呼び出し・メンバの解決は型検査の後に集めて書き出す
void lsp_nav_collect_pre(Function* user_prog, const char* text, const LspDocInfo* info);
void lsp_nav_emit(int fd, Function* user_prog, const LspSemToken* tokens, long ntokens);

// シンボル表の収集（子プロセス側。lsp_hover.c）
void lsp_symbols_emit(int fd, Function* whole, Function* user, const char* text,
                      const LspSemToken* tokens, long ntokens);

// 署名の書き方
enum {
    LSP_SIG_OWNER = 1, // メソッドにクラス名を付ける
    LSP_SIG_SELF = 2,  // self を引数に含める
    LSP_SIG_SELF_SHORT = 4, // self を型なしで含める
};
// `def name(params) -> 型`。name は関数値を束縛した名前で、省略時は関数自身の名前
void lsp_print_signature(FILE* out, const Function* fn, int flags, const char* name, int name_len);
// 利用者向けの型の表示。分からないときは NULL
const char* lsp_type_name(Type* type);
// 型の値が持つメソッドのクラス名（[int] は "array"）。無ければ NULL
const char* lsp_type_owner(Type* type, char* buf, size_t size);

extern const char lsp_semantic_tokens_capability[];
// 子の出力から、最初の tag の区切りを複製する。無ければ NULL
char* lsp_first_section(const char* data, long len, int tag);

// 文字列を JSON の文字列リテラルとして追加する（lsp.c）
void lsp_add_json_string(Buf* b, const char* s);

// textDocument/completion と signatureHelp の result JSON（lsp_complete.c）。
// off はカーソルのバイト位置。戻り値は呼び出し側で解放する
char* lsp_completion(const char* text, long off, const LspDocInfo* info, bool utf8);
char* lsp_signature_help(const char* text, long off, const LspDocInfo* info, bool parameter_offsets);

// 解析結果から答える要求（lsp_features.c）。戻り値は呼び出し側で解放する
#define LSP_SHOW_COMPLEXITY "spell.showComplexity"
char* lsp_code_lenses(const char* text, const LspAnalysis* a, const char* uri, bool utf8);
char* lsp_inlay_hints(const char* text, const LspAnalysis* a, long start, long end, bool utf8,
                      bool rw, bool types);

// 診断 1 件の JSON（publishDiagnostics と CodeAction で同じ形にする）
void lsp_add_diagnostic(Buf* b, const char* text, const struct OneDiag* d, bool utf8);
// [start, end] にかかる診断と、context に挙がった診断（[from, to] の組）の修正案
char* lsp_code_actions(const char* text, const LspAnalysis* a, const char* uri, long start, long end,
                       const long (*context)[2], int ncontext, bool utf8);

// off の識別子の定義（Location）、同じ解決先の出現（highlight / references）
char* lsp_definition(const char* text, const LspAnalysis* a, const char* uri, long off, bool utf8);
char* lsp_document_highlight(const char* text, const LspAnalysis* a, long off, bool utf8);
char* lsp_references(const char* text, const LspAnalysis* a, const char* uri, long off,
                     bool declaration, bool utf8);
// 改名できないときは *error に理由を返し、戻り値は NULL。改名の結果は
// 適用後の本文を解析し直し、解決先と診断が変わらないことを確かめる
char* lsp_prepare_rename(const char* text, const LspAnalysis* a, long off, bool utf8,
                         char* error, size_t size);
char* lsp_rename(const char* text, const LspAnalysis* a, const LspDocInfo* info, const char* uri,
                 long off, const char* name, bool utf8, char* error, size_t size);

// 行と列（交渉したエンコーディングの単位）をバイト位置へ。範囲外は -1
long lsp_pos_to_offset(const char* text, long line, long column, bool utf8);

// カーソル位置のシンボルの表示テキストと範囲。無ければ NULL
const char* lsp_hover_lookup(const LspAnalysis* a, const char* text, long line, long column,
                             bool utf8, long* start, long* end);
// 戻り値は呼び出し側で解放する。
char* lsp_semantic_tokens_result(const char* text, const LspSemToken* tokens, long count,
                                 bool client_prefers_utf8);

// `a.sum(f)` は和が int / inf のとき内部名の本体（__sum_int / __sum_inf）に
// 解決される。利用者へは書いた名前の `sum` のうち、f の引数の個数が同じ定義
// として見せる
static inline Function* lsp_written_method(Function* fn) {
    if (!fn || !fn->from_prelude || !fn->klass || fn->len != 9
            || (memcmp(fn->name, "__sum_int", 9) && memcmp(fn->name, "__sum_inf", 9))) {
        return fn;
    }
    for (Function* f = fn_index_bucket("sum", 3); f; f = f->name_next) {
        if (f->klass == fn->klass && f->len == 3 && !memcmp(f->name, "sum", 3)
                && f->nparams == 2 && f->param_types[1] && fn->param_types[1]
                && f->param_types[1]->kind == TY_FUNC && fn->param_types[1]->kind == TY_FUNC
                && f->param_types[1]->func_nparams == fn->param_types[1]->func_nparams) {
            return f;
        }
    }
    return fn;
}

#endif
