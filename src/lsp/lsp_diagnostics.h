#ifndef LSP_DIAGNOSTICS_H
#define LSP_DIAGNOSTICS_H

#include "spell.h"

typedef struct {
    long start_line;
    long start_char;
    long end_line;
    long end_char;
    int severity; // 1 = Error、2 = Warning。0 は未設定で Error 扱い
    char message[4096];
} OneDiag;

typedef struct {
    int count;
    OneDiag diags[ERROR_DIAG_MAX];
} CheckResult;

// バイトオフセットを行・列（0始まり、列は文字＝コードポイント単位）へ
static inline void offset_to_pos(const char* text, long off, long* line, long* ch) {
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

typedef struct {
    Function* func;
    int count;
    const char* names[MAX_PARAMS];
    long lens[MAX_PARAMS];
} SemParams;

// パース直後の AST を走査する。引数名には LSP の既存の定義走査を使う。
void lsp_collect_variable_diagnostics(Function* user_prog, const char* text, bool is_prelude,
                                      SemParams* (*params_for)(Function*),
                                      void (*collect_lambda_def)(Node*));
// コンパイラの診断の後に、未定義・未使用の順で追加する。
void lsp_merge_variable_diagnostics(CheckResult* res, const char* text);

#endif
