#ifndef LSP_DIAGNOSTICS_H
#define LSP_DIAGNOSTICS_H

#include "lsp_internal.h"

typedef struct OneDiag {
    // 範囲は本文のバイトオフセットで持つ。行・列への変換は、交渉した
    // エンコーディング（UTF-8 / UTF-16）を知っている親が送信時に行う
    long start_off;
    long end_off;
    int severity; // 1 = Error、2 = Warning。0 は未設定で Error 扱い
    bool unused_var; // 未使用変数の警告（`_` 始まりへの改名を提案する）
    int nfixes;      // コンパイラが登録した修正案
    ErrorFix fixes[ERROR_FIX_MAX];
    char message[4096];
} OneDiag;

typedef struct {
    int count;
    OneDiag diags[ERROR_DIAG_MAX];
} CheckResult;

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

// 使われない返り値の警告（lsp_unused_result.c）。型検査の前に利用者の
// 式文を控え、型検査の後で効果の有無を判定して、診断へ足す
void lsp_collect_expression_statements(Function* user_prog, const char* text);
void lsp_judge_expression_statements(Function* prog);
void lsp_merge_unused_results(CheckResult* res);

// 文書を子プロセスで解析する（lsp_analyze.c）。診断は diags に、残りは out に入る
void lsp_analyze(const char* text, const LspDocInfo* info, CheckResult* diags, LspAnalysis* out);

#endif
