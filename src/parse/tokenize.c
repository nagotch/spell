#define _POSIX_C_SOURCE 200809L
#include "spell.h"

Token* token = NULL;

// 字句解析中の現在の行番号。new_token が各トークンへ記録する（
// 文の終わりを改行で判定するために使う）
static int cur_line = 1;
static char* cur_line_start;

static Token* new_token(TokenKind token_kind, Token* pre_token_ptr) {
    Token* next_token_ptr = calloc(1, sizeof(Token));
    pre_token_ptr->next = next_token_ptr;
    next_token_ptr->kind = token_kind;
    next_token_ptr->line = cur_line;
    next_token_ptr->line_start = cur_line_start;
    next_token_ptr->prev = pre_token_ptr;
    return next_token_ptr;
}

static bool can_use_variables_first(char c) {
    return ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || c == '_';
}

static bool can_use_variables(char c) {
    return ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || c == '_' || ('0' <= c && c <= '9');
}

// 診断に埋め込む、p の 1 文字の表記。*len に文字のバイト数を返す。
// 不正な UTF-8 のバイトはそのまま出さず `<0xE3>` の形にする
static const char* diag_char(const char* p, int* len) {
    static char buf[8];
    *len = utf8_seq_len(p);
    if (*len == 1 && (unsigned char)*p >= 0x80) {
        snprintf(buf, sizeof(buf), "<0x%02X>", (unsigned char)*p);
    } else {
        memcpy(buf, p, *len);
        buf[*len] = '\0';
    }
    return buf;
}

static Token* tokenize_str_literal(char** endptr, Token* last_token_ptr);
static Token* tokenize_fstr_literal(char** endptr, Token* last_token_ptr);

// 整数リテラル: 10進数字の並びに、桁区切りの `_` と
// 指数部 `e<非負整数>` を書ける（`1_000_000`、`1e6`、`12_3e4_5`）。
// `_` は数字と数字の間だけに置け、指数部の前後にも置けない。
// 指数は 10 の冪を掛ける意味で、結果は int64 に収まらなければ
// コンパイルエラー。`1..10` の範囲記法とは衝突しない（`.` は
// リテラルの一部として読まない）。`e` の直後に数字も `_` も無い
// 場合は指数部として読まず、従来どおり識別子として残す
// （`1else` のような並置の診断を変えないため）。ただし `e-` /
// `e+` は負・符号つき指数のつもりとみなして明示エラーにする
static Token* tokenize_number_literal(char** endptr, Token* last_token_ptr) {
    char* first = *endptr;
    char* p = first;
    unsigned long long value = 0;
    bool overflow = false;
    while (isdigit(*p) || *p == '_') {
        if (*p == '_') {
            if (!isdigit(p[1])) {
                error_at(p - src, p - src + 1, "整数リテラルの`_`は数字と数字の間にだけ書けます");
            }
            p++;
            continue;
        }
        unsigned int digit = (unsigned int)(*p - '0');
        if (value > (9223372036854775807ULL - digit) / 10ULL) {
            overflow = true;
        } else if (!overflow) {
            value = value * 10ULL + digit;
        }
        p++;
    }
    if (*p == '.' && isdigit(p[1])) {
        // 浮動小数点リテラル（`1.5`, `3.14_15`, `1.5e-3`）。`1..10` の範囲記法とは
        // `.` の直後が数字かどうかで区別する。
        p++;
        while (isdigit(*p) || *p == '_') {
            if (*p == '_') {
                if (!isdigit(p[1])) {
                    error_at(p - src, p - src + 1, "浮動小数点リテラルの`_`は数字と数字の間にだけ書けます");
                }
                p++;
                continue;
            }
            p++;
        }
        if (*p == 'e' || *p == 'E') {
            char* exp_mark = p;
            p++;
            if (*p == '+' || *p == '-') {
                p++;
            }
            if (!isdigit(*p)) {
                error_at(exp_mark - src, p - src, "浮動小数点リテラルの指数には数字が必要です");
            }
            while (isdigit(*p) || *p == '_') {
                if (*p == '_') {
                    if (!isdigit(p[1])) {
                        error_at(p - src, p - src + 1, "浮動小数点リテラルの`_`は数字と数字の間にだけ書けます");
                    }
                    p++;
                    continue;
                }
                p++;
            }
        }
        int flen = (int)(p - first);
        char* buf = malloc(flen + 1);
        int bi = 0;
        for (int i = 0; i < flen; i++) {
            if (first[i] != '_') {
                buf[bi++] = first[i];
            }
        }
        buf[bi] = '\0';
        double fval = strtod(buf, NULL);
        free(buf);
        last_token_ptr = new_token(TK_FLOAT, last_token_ptr);
        last_token_ptr->fval = fval;
        last_token_ptr->len = flen;
        last_token_ptr->str = first;
        *endptr = p;
        return last_token_ptr;
    }
    if ((*p == 'e' || *p == 'E') && (isdigit(p[1]) || p[1] == '_'
            || p[1] == '-' || p[1] == '+')) {
        char* exp_mark = p;
        p++;
        if (*p == '-' || *p == '+') {
            error_at(exp_mark - src, p - src + 1, "整数リテラルの指数に符号は書けません（非負の整数だけです）");
        }
        if (!isdigit(*p)) {
            error_at(exp_mark - src, p - src + 1, "整数リテラルの指数は数字で始めてください（`e`の直後に`_`は書けません）");
        }
        long exponent = 0;
        while (isdigit(*p) || *p == '_') {
            if (*p == '_') {
                if (!isdigit(p[1])) {
                    error_at(p - src, p - src + 1, "整数リテラルの`_`は数字と数字の間にだけ書けます");
                }
                p++;
                continue;
            }
            // 指数が巨大でも、値が 0 の場合を除いて溢れるだけなので
            // 途中で頭打ちにする（桁数ぶんのループを回さない）
            if (exponent < 1000000L) {
                exponent = exponent * 10L + (*p - '0');
            }
            p++;
        }
        if (value != 0) {
            for (long i = 0; i < exponent; i++) {
                if (value > 9223372036854775807ULL / 10ULL) {
                    overflow = true;
                    break;
                }
                value *= 10ULL;
            }
        }
    }
    if (overflow) {
        error_at(first - src, p - src, "整数リテラル`%.*s`は int の範囲（最大 9223372036854775807）を超えています", (int)(p - first), first);
    }
    last_token_ptr = new_token(TK_NUM, last_token_ptr);
    last_token_ptr->val = (long)value;
    last_token_ptr->len = p - first;
    last_token_ptr->str = first;
    *endptr = p;
    return last_token_ptr;
}

// 2 進・16 進の整数リテラル（`0b1011`、`0xff`、`0XFF`、`0b1010_0101`）。
// 接頭辞は `0b` / `0B` / `0x` / `0X`。桁区切りの `_` は 10 進と同じく
// 数字と数字の間だけに置ける（`0x_ff` や `0xff_` はエラー）。値は 10 進と
// 同じ int64 の範囲（最大 0x7fffffffffffffff）で、超えるとコンパイルエラー。
// 指数部は無く、`0x1e5` の `e` は 16 進の桁。接頭辞の後に桁が無い場合と、
// 桁の直後に英数字（`0xfg`）が続く場合も明示エラーにする
static bool is_radix_digit(char c, bool is_hex) {
    if (c >= '0' && c <= '9') {
        return true;
    }
    return is_hex && ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'));
}

static Token* tokenize_radix_literal(char** endptr, Token* last_token_ptr) {
    char* first = *endptr;
    char* p = first + 2;
    bool is_hex = (first[1] == 'x' || first[1] == 'X');
    unsigned long long radix = is_hex ? 16ULL : 2ULL;
    unsigned long long value = 0;
    bool overflow = false;
    bool any = false;
    while (is_radix_digit(*p, is_hex) || *p == '_') {
        if (*p == '_') {
            if (!any || !is_radix_digit(p[1], is_hex)) {
                error_at(p - src, p - src + 1, "整数リテラルの`_`は数字と数字の間にだけ書けます");
            }
            p++;
            continue;
        }
        unsigned long long digit;
        if (*p <= '9') {
            digit = (unsigned long long)(*p - '0');
        } else if (*p >= 'a') {
            digit = (unsigned long long)(*p - 'a' + 10);
        } else {
            digit = (unsigned long long)(*p - 'A' + 10);
        }
        if (!is_hex && digit > 1) {
            error_at(p - src, p - src + 1, "2 進リテラルに使えるのは 0 と 1 だけです");
        }
        any = true;
        if (value > (9223372036854775807ULL - digit) / radix) {
            overflow = true;
        } else if (!overflow) {
            value = value * radix + digit;
        }
        p++;
    }
    if (!any) {
        error_at(first - src, p - src, is_hex ? "`0x`の後に16進数字が必要です" : "`0b`の後に 0 か 1 が必要です");
    }
    if (can_use_variables(*p)) {
        error_at(p - src, p - src + 1, is_hex ? "16 進リテラルに使えない文字です" : "2 進リテラルに使えない文字です");
    }
    if (overflow) {
        error_at(first - src, p - src, "整数リテラル`%.*s`は int の範囲（最大 9223372036854775807）を超えています", (int)(p - first), first);
    }
    last_token_ptr = new_token(TK_NUM, last_token_ptr);
    last_token_ptr->val = (long)value;
    last_token_ptr->len = p - first;
    last_token_ptr->str = first;
    *endptr = p;
    return last_token_ptr;
}

Token* tokenize(char* s) {
    Token first_token = {0};
    Token* last_token_ptr = &first_token;
    cur_line = 1;
    cur_line_start = s;

    char** endptr = &s;
    while (**endptr != '\0') {
        if (isspace((unsigned char)**endptr)) {
            if (**endptr == '\n') {
                cur_line++;
                cur_line_start = *endptr + 1;
            }
            (*endptr)++;
            continue;
        }

        // 属性記法 `#[...]` は行コメント `#` より先にトークン化する
        if ((*endptr)[0] == '#' && (*endptr)[1] == '[') {
            last_token_ptr = new_token(TK_SYMBOL, last_token_ptr);
            last_token_ptr->str = *endptr;
            last_token_ptr->len = 2;
            *endptr += 2;
            continue;
        }

        // 行コメント: `#` から行末まで。文字列の外なら
        // 行頭・行の途中を問わない（Python 式）
        if (**endptr == '#') {
            while (**endptr != '\n' && **endptr != '\0') {
                (*endptr)++;
            }
            continue;
        }

        if (!memcmp(*endptr, "/*", 2)) {
            char* q = strstr(*endptr + 2, "*/");
            if (!q) {
                error_at(*endptr - src, *endptr - src + 2, "コメントを閉じる`*/`がないまま、ファイルの末尾に達しました");
            }
            for (char* p = *endptr; p < q + 2; p++) {
                if (*p == '\n') {
                    cur_line++;
                    cur_line_start = p + 1;
                }
            }
            *endptr = q + 2;
            continue;
        }

        bool is_symbol = false;
        char* targets[] = {
            // 3文字の記号は2文字より先に試す（`>>>` は文字列入力の文）
            ">>>",
            "<=>",
            "<->",
            // ビット演算の複合代入。`<<` / `>>` より先に試す
            "<<=",
            ">>=",
            // 分数演算子の複合代入。`//` より先に試す
            "//=",
            "/^=",
            ":=",
            "==",
            "!=",
            "<=",
            ">=",
            "<<",
            ">>",
            "&&",
            "||",
            // ビット演算の複合代入
            "&=",
            "|=",
            "^=",
            "|",
            "+=",
            "-=",
            "**=",
            "**",
            "*=",
            // 分数演算子。`/` より先に試す
            "//",
            "/^",
            "/=",
            "%=",
            "->",
            "=>",
            "<-",
            "..=",
            "..",
            "++",
            "--",
            "+%",
            "-%",
            "*%",
            "+",
            "-",
            "*",
            "/",
            "(",
            ")",
            "<",
            ">",
            "=",
            ";",
            "{",
            "}",
            ",",
            "&",
            "[",
            "]",
            ".",
            "%",
            "!",
            "::",
            ":",
            "@",
            "^",
            // ビット反転
            "~",
            "?",
            // 借用引数の記号形:
            // 引数名の前置でのみ意味を持つ
            "$",
        };
        size_t targets_size = sizeof(targets) / sizeof(targets[0]);
        for (int i = 0; i < targets_size; i++) {
            char* target = targets[i];
            int target_len = strlen(target);
            if (!strncmp(*endptr, target, target_len)) {
                last_token_ptr = new_token(TK_SYMBOL, last_token_ptr);
                last_token_ptr->str = *endptr;
                last_token_ptr->len = target_len;
                (*endptr) += target_len;
                is_symbol = true;
                break;
            }
        }
        if (is_symbol) {
            continue;
        }

        if ((*endptr)[0] == '0' && ((*endptr)[1] == 'x' || (*endptr)[1] == 'X'
                || (*endptr)[1] == 'b' || (*endptr)[1] == 'B')) {
            last_token_ptr = tokenize_radix_literal(endptr, last_token_ptr);
            continue;
        }

        if (isdigit((unsigned char)**endptr)) {
            last_token_ptr = tokenize_number_literal(endptr, last_token_ptr);
            continue;
        }

        char* keywords[] = {
            "return",
            "if",
            "else",
            "while",
            "for",
            "break",
            "continue",
            "def",
            "class",
            "in",
            "elif",
            "in_str",
            "in_line",
            "yn",
            "fn",
            "and",
            "or",
            "not",
            "assert",
        };
        Keyword kinds[] = {
            KW_RETURN,
            KW_IF,
            KW_ELSE,
            KW_WHILE,
            KW_FOR,
            KW_BREAK,
            KW_CONTINUE,
            KW_DEF,
            KW_CLASS,
            KW_IN,
            KW_ELIF,
            KW_IN_STR,
            KW_IN_LINE,
            KW_YN,
            KW_FN,
            KW_AND,
            KW_OR,
            KW_NOT,
            KW_ASSERT,
        };
        bool is_keyword = false;
        size_t keywords_size = sizeof(keywords) / sizeof(keywords[0]);
        for (int i = 0; i < keywords_size; i++) {
            char* keyword = keywords[i];
            size_t keyword_size = strlen(keyword);
            Keyword kind = kinds[i];
            if (!strncmp(*endptr, keyword, keyword_size) && !can_use_variables((*endptr)[keyword_size])) {
                last_token_ptr = new_token(TK_KEYWORD, last_token_ptr);
                last_token_ptr->keyword = kind;
                last_token_ptr->len = keyword_size;
                last_token_ptr->str = *endptr;
                *endptr += keyword_size;
                is_keyword = true;
                break;
            }
        }
        if (is_keyword) {
            continue;
        }

        // f-string: 識別子 `f` の直後に引用符が続く形だけを
        // 特別扱いする。`f` という変数の直後に文字列が隣接する書き方は
        // 他に無いため、通常の識別子・文字列と衝突しない
        if (**endptr == 'f' && ((*endptr)[1] == '\"' || (*endptr)[1] == '\'')) {
            last_token_ptr = tokenize_fstr_literal(endptr, last_token_ptr);
            continue;
        }

        if (**endptr == '\"' || **endptr == '\'') {
            last_token_ptr = tokenize_str_literal(endptr, last_token_ptr);
            continue;
        }

        if (can_use_variables_first(**endptr)) {
            last_token_ptr = new_token(TK_IDENT, last_token_ptr);
            last_token_ptr->str = *endptr;
            last_token_ptr->len = 0;
            while (can_use_variables(**endptr)) {
                last_token_ptr->len++;
                (*endptr)++;
            }
            continue;
        }

        int len;
        const char* text = diag_char(*endptr, &len);
        error_at(*endptr - src, *endptr - src + len, "ここでは文字`%s`を使えません", text);
    }
    last_token_ptr = new_token(TK_EOF, last_token_ptr);
    last_token_ptr->str = *endptr;
    // 先頭トークンの prev は、スタック上のダミーを指したままにしない
    first_token.next->prev = NULL;
    return first_token.next;
}

static int hex_digit_value(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

// エスケープ1つ分をデコードする。*endptr が `\` を指している状態で
// 呼び、デコードしたバイトを返して *endptr をエスケープ列の直後まで
// 進める。対応表: \n \t \r \\ \" \' \0 と
// \xHH（16進2桁）。それ以外は黙って文字化けさせず、位置つきエラーに
// する。first はリテラルの開始位置、quote は引用符（未終了エラーの
// 表示用）
static int decode_escape(char** endptr, char* first, char quote) {
    char e = (*endptr)[1];
    int val;
    if (e == 'n') {
        val = 10;
    } else if (e == 't') {
        val = 9;
    } else if (e == 'r') {
        val = 13;
    } else if (e == '\\') {
        val = 92;
    } else if (e == '\"') {
        val = 34;
    } else if (e == '\'') {
        val = 39;
    } else if (e == '0') {
        val = 0;
    } else if (e == 'x') {
        int hi = hex_digit_value((*endptr)[2]);
        // [2] が終端なら [3] は読みに行かない
        int lo = (*endptr)[2] ? hex_digit_value((*endptr)[3]) : -1;
        if (hi < 0 || lo < 0) {
            // 不正な場合は16進2桁分を読み進めない（直後の
            // 閉じ引用符や終端を越えて進まないため）
            error_at(*endptr - src, *endptr - src + 2, "`\\x`の後には16進数2桁が必要です");
            val = 0;
        } else {
            val = hi * 16 + lo;
            *endptr += 2;
        }
    } else if (e == '\0') {
        // バックスラッシュの直後で入力が尽きた。通常の
        // 未終了エラーとして扱う
        error_at(first - src, first - src + 1, "文字列を閉じる`%c`がないまま、ファイルの末尾に達しました", quote);
        val = 0;
    } else {
        int len;
        const char* text = diag_char(*endptr + 1, &len);
        error_at(*endptr - src, *endptr - src + 1 + len, "文字列ではエスケープ`\\%s`は使えません", text);
        val = e;
    }
    *endptr += 2;
    return val;
}

static bool opens_doc_argument(Token* open) {
    if (open->kind != TK_SYMBOL || open->len != 1 || *open->str != '(') return false;
    Token* name = open->prev;
    if (!name || name->kind != TK_IDENT || name->len != 3 || memcmp(name->str, "doc", 3))
        return false;
    Token* attr = name->prev;
    return attr && attr->kind == TK_SYMBOL && attr->len == 2 && !memcmp(attr->str, "#[", 2);
}

static int copy_doc_text(char* buf, const char* start, const char* end) {
    const char* indent = NULL;
    size_t common = 0;
    for (const char* line = start; line < end;) {
        const char* p = line;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p < end && *p != '\n' && !(*p == '\r' && p + 1 < end && p[1] == '\n')) {
            size_t width = p - line;
            if (!indent) {
                indent = line;
                common = width;
            } else {
                size_t shared = 0;
                while (shared < common && shared < width && indent[shared] == line[shared]) {
                    shared++;
                }
                common = shared;
            }
        }
        const char* newline = memchr(p, '\n', end - p);
        if (!newline) break;
        cur_line++;
        line = newline + 1;
        cur_line_start = (char*)line;
    }

    int len = 0;
    for (const char* line = start; line < end;) {
        const char* newline = memchr(line, '\n', end - line);
        const char* limit = newline ? newline + 1 : end;
        const char* p = line;
        while (p < limit && (*p == ' ' || *p == '\t')) p++;
        bool blank = p == end || *p == '\n' || (newline && p == newline - 1 && *p == '\r');
        const char* content = blank ? p : line + common;
        memcpy(buf + len, content, limit - content);
        len += limit - content;
        line = limit;
    }
    return len;
}

static Token* tokenize_str_literal(char** endptr, Token* last_token_ptr) {
    char* first = *endptr;
    // 開始クォート（`"` または `'`）と同じ文字で閉じる。どちらの形でも
    // 同じ文字列リテラルで、エスケープの規則も共通
    char quote = **endptr;
    // ponytail: 三重引用符は doc 専用。式や補間に広げる場合は
    // 文字列リテラル全体の規則として設計する。
    bool multiline = quote == '"' && !strncmp(first, "\"\"\"", 3)
        && opens_doc_argument(last_token_ptr);
    last_token_ptr = new_token(TK_STR, last_token_ptr);
    int len = 0;
    char* buf;
    if (multiline) {
        char* start = first + 3;
        char* end = strstr(start, "\"\"\"");
        if (!end) {
            error_at(first - src, first - src + 3, "doc の三重引用符が閉じていません");
            exit(1);
        }
        buf = malloc(end - start + 1);
        len = copy_doc_text(buf, start, end);
        *endptr = end + 3;
    } else {
        (*endptr)++;
        // 閉じ引用符までの長さだけ確保する。残りのソース全体ぶんを取ると、
        // 文字列の多い表でメモリを使い切る
        char* close = *endptr;
        while (*close != quote && *close != '\0' && *close != '\n') {
            close += *close == '\\' && close[1] != '\0' ? 2 : 1;
        }
        buf = malloc(close - *endptr + 1);
        while (**endptr != quote) {
            if (**endptr == '\0' || **endptr == '\n') {
                error_at(first - src, first - src + 1, "文字列を閉じる`%c`がないまま、ファイルの末尾に達しました", quote);
            }
            if (**endptr == '\\') {
                buf[len] = decode_escape(endptr, first, quote);
            } else {
                buf[len] = **endptr;
                (*endptr)++;
            }
            len++;
        }
        (*endptr)++;
    }
    last_token_ptr->str = buf;
    last_token_ptr->len = len;
    // str はデコード済みバッファで、利用者ソース内の位置を持たない。
    // 診断の位置回復（error_node）用に、開始クォートのオフセットを
    // 1 始まりで val へ残す（val は TK_STR では未使用）。prelude の
    // トークンは対象外（val は利用者ソースのオフセットとして
    // 解釈されるため、混ぜると誤った位置になる）
    if (!spell_loading_prelude) {
        last_token_ptr->val = (long)(first - src) + 1;
        last_token_ptr->src_len = (int)(*endptr - first);
    }
    return last_token_ptr;
}

// f-string の式部の中にある文字列リテラルを読み飛ばす。p が引用符を
// 指している状態で呼び、閉じ引用符の直後を返す。中身の波括弧は
// 数えない（文字列の中ではただの文字）。閉じないまま入力が尽きたら
// NULL を返す（式部の中では、文字列が閉じないことは補間の `}` も
// 無いということなので、呼び出し側が `{` の位置でエラーにする）
static char* fstr_scan_skip_string(char* p) {
    char q = *p;
    p++;
    while (*p != q) {
        if (*p == '\0' || *p == '\n') {
            return NULL;
        }
        if (*p == '\\') {
            p++;
            if (*p == '\0') {
                return NULL;
            }
        }
        p++;
    }
    return p + 1;
}

static char* scan_fstr_literal(char* first);

// f-string リテラルの構造検査。first が `f` を指している
// 状態で呼び、閉じ引用符の直後を返す。ここでは閉じ引用符の探索と
// 波括弧の構造検査だけを行い、部品への分割とデコードはパーサに
// 任せる。構造エラー（`{` の閉じ忘れ、空の `{}`、対応しない `}`、
// 式の中の `{`、未終了）は全てこの段階で位置つきエラーにする。
// 式部の中の文字列と入れ子の f-string は、それぞれ丸ごと読み
// 飛ばす（入れ子は再帰で検査する）。式部の中で文字列が閉じない
// 場合は、その補間の `}` も無いということなので、`{` の閉じ
// 忘れとして報告する
static char* scan_fstr_literal(char* first) {
    char quote = first[1];
    char* p = first + 2;
    while (true) {
        char c = *p;
        if (c == '\0' || c == '\n') {
            error_at(first - src, first - src + 2, "文字列を閉じる`%c`がないまま、ファイルの末尾に達しました", quote);
        }
        if (c == quote) {
            p++;
            break;
        }
        if (c == '\\') {
            // エスケープされた文字を読み飛ばす（正しさはデコード時に判定する）
            if (p[1] == '\0') {
                error_at(first - src, first - src + 2, "文字列を閉じる`%c`がないまま、ファイルの末尾に達しました", quote);
            }
            p += 2;
            continue;
        }
        if ((c == '{' || c == '}') && p[1] == c) {
            error_at(p - src, p - src + 2,
                "f-string の旧形式のエスケープ`%c%c`は廃止されました。`\\%c`に書き換えてください", c, c, c);
            p += 2;
            continue;
        }
        if (c == '{') {
            // 式部: 対応する `}` まで。中の文字列は丸ごと読み飛ばし、
            // 波括弧の入れ子（ラムダ本体などのブロック）は v1 では
            // 未対応としてエラーにする
            char* brace = p;
            p++;
            if (*p == '}') {
                error_at(brace - src, brace - src + 2, "f-string の`{}`には式が必要です");
            }
            while (true) {
                char d = *p;
                if (d == '\0' || d == '\n') {
                    error_at(brace - src, brace - src + 1, "f-string の`{`を閉じる`}`がありません");
                }
                if (d == 'f' && (p[1] == '"' || p[1] == '\'') && !can_use_variables(p[-1])) {
                    // 入れ子の f-string は1リテラルとして読み飛ばす
                    // （その式部の中の文字列の波括弧に惑わされない）
                    p = scan_fstr_literal(p);
                    continue;
                }
                if (d == '"' || d == '\'') {
                    char* np = fstr_scan_skip_string(p);
                    if (!np) {
                        error_at(brace - src, brace - src + 1, "f-string の`{`を閉じる`}`がありません");
                    }
                    p = np;
                    continue;
                }
                if (d == '{') {
                    error_at(p - src, p - src + 1, "f-string の式の中では`{`は使えません");
                }
                if (d == '}') {
                    p++;
                    break;
                }
                p++;
            }
            continue;
        }
        if (c == '}') {
            error_at(p - src, p - src + 1, "f-string の`}`には対応する`{`がありません");
        }
        p++;
    }
    return p;
}

// *endptr が `f` を指している状態で呼ぶ。リテラル全体を1つの
// TK_FSTR トークンにする（str は `f` の位置、len は全体の長さ）
static Token* tokenize_fstr_literal(char** endptr, Token* last_token_ptr) {
    char* first = *endptr;
    char* end = scan_fstr_literal(first);
    last_token_ptr = new_token(TK_FSTR, last_token_ptr);
    last_token_ptr->str = first;
    last_token_ptr->len = end - first;
    *endptr = end;
    return last_token_ptr;
}

// リテラル1つ分を読み飛ばし、閉じ引用符の直後を返す。p は引用符、
// または `f` の位置（直後が引用符）を指す。構造は字句解析で検査
// 済みの前提で検証はせず、字句解析と全く同じ境界で読み飛ばす。
// パーサ（expr.c）が式部の終端を探すために使う
char* fstr_skip_literal(char* p) {
    if (p[0] == 'f' && (p[1] == '"' || p[1] == '\'')) {
        char quote = p[1];
        p += 2;
        while (*p != quote) {
            if (*p == '\\') {
                p += 2;
                continue;
            }
            if (*p == '{') {
                p++;
                while (*p != '}') {
                    if (*p == '"' || *p == '\'' ||
                        (*p == 'f' && (p[1] == '"' || p[1] == '\'') && !can_use_variables(p[-1]))) {
                        p = fstr_skip_literal(p);
                        continue;
                    }
                    p++;
                }
                p++;
                continue;
            }
            p++;
        }
        return p + 1;
    }
    char q = *p;
    p++;
    while (*p != q) {
        if (*p == '\\') {
            p++;
        }
        p++;
    }
    return p + 1;
}

// f-string のリテラル部分 [start, end) をデコードする（spell.h の
// 宣言を参照）。波括弧以外のエスケープは通常の文字列と同じ
// decode_escape で解釈する
char* decode_fstr_literal(char* start, char* end, int* out_len, char* first, char quote) {
    char* buf = malloc((end - start) + 1);
    int len = 0;
    char* p = start;
    while (p < end) {
        if (*p != '\\') {
            buf[len++] = *p++;
        } else if (p[1] == '{' || p[1] == '}') {
            buf[len++] = p[1];
            p += 2;
        } else {
            buf[len++] = decode_escape(&p, first, quote);
        }
    }
    buf[len] = '\0';
    *out_len = len;
    return buf;
}

long token_start(Token* tok) {
    if (tok->kind != TK_STR) {
        return tok->str - src;
    }
    // 文字列トークンの str はデコード済みの別バッファを指すので、src との
    // 差は取れない。利用者ソースのものは val に開始位置がある
    if (tok->val > 0) {
        return tok->val - 1;
    }
    // prelude と合成したトークンは位置を持たない。直前のトークンがあれば
    // その終端を使う（少なくともソースの外は指さない）
    return tok->prev ? token_end(tok->prev) : 0;
}

long token_end(Token* tok) {
    if (tok->kind == TK_STR && tok->val > 0) {
        return token_start(tok) + tok->src_len;
    }
    return token_start(tok) + (tok->kind == TK_STR ? 0 : tok->len);
}

char* token_text(Token* tok) {
    static char buf[256];
    switch (tok->kind) {
        case TK_NUM:
            snprintf(buf, sizeof(buf), "数値`%ld`", tok->val);
            break;
        case TK_FLOAT:
            snprintf(buf, sizeof(buf), "浮動小数点数`%.*s`", tok->len, tok->str);
            break;
        case TK_EOF:
            return NULL;
            break;
        case TK_IDENT:
            snprintf(buf, sizeof(buf), "名前`%.*s`", tok->len, tok->str);
            break;
        case TK_KEYWORD:
        case TK_SYMBOL:
            snprintf(buf, sizeof(buf), "`%.*s`", tok->len, tok->str);
            break;
        case TK_STR:
        case TK_FSTR:
            snprintf(buf, sizeof(buf), "文字列");
            break;
    }
    return buf;
}

// 「〜が必要ですが、」の後ろに続く文。EOF のときは token_text() が NULL を返すため専用の文言にする
char* token_found_text(Token* tok) {
    static char buf[320];
    if (tok->kind == TK_EOF) return "ファイルの末尾に達しました";
    snprintf(buf, sizeof(buf), "%sが見つかりました", token_text(tok));
    return buf;
}

// 標準モジュールのパスから表示名を作る。`.../std/core.sp` は `std/core.sp`、
// それ以外はファイル名部分だけにする
const char* spell_module_display_name(const char* path) {
    static char* last_path;
    static const char* last_name;
    if (!path) return "prelude.sp";
    if (last_path && !strcmp(last_path, path)) return last_name;
    const char* std = NULL;
    for (const char* p = strstr(path, "std/"); p; p = strstr(p + 1, "std/")) {
        if (p == path || p[-1] == '/') std = p;
    }
    const char* slash = strrchr(path, '/');
    last_path = strdup(path);
    last_name = strdup(std ? std : slash ? slash + 1 : path);
    return last_name;
}
