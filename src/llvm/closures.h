#pragma once

#include "spell.h"

// 関数値の呼び出しと捕捉を軽くするための、プログラム全体の解析。
// 結果は次の印に書く。意味論は変えない。asm バックエンドは Capture.borrowed だけを使う。
//
// - Function.llvm_stable_fn_params: 本体で書き換えない関数型の引数。
//   コードポインタを入口で1回だけ読める
// - Node.closure_on_stack: 持ち続けられないラムダ。環境をスタックに置ける
// - Node.closure_release: 呼び出し先が持ち続けない引数のラムダ。呼び出し後に解放する
// - Capture.borrowed: 複製しなくても値の独立性が変わらない捕捉
// - Node.devirt_target: 呼ぶ関数が1つに定まる、フィールドの関数値の呼び出し
//
// optimize が偽なら、Capture.borrowed と Node.closure_release だけを付ける
void closures_analyze(Function* prog, bool optimize);
bool closure_capture_escapes(Node* lambda, Capture* capture);
