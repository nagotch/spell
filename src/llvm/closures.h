#pragma once

#include "spell.h"

// 関数値の呼び出しを軽くするための、プログラム全体の解析（LLVM バックエンド専用）。
// 結果は次の印に書く。意味論は変えない。
//
// - Function.llvm_stable_fn_params: 本体で書き換えない関数型の引数。
//   コードポインタを入口で1回だけ読める
// - Node.closure_on_stack: 呼び出し先が持ち続けないラムダ。環境をスタックに置ける
// - Node.devirt_target: 呼ぶ関数が1つに定まる、フィールドの関数値の呼び出し
void closures_analyze(Function* prog);
