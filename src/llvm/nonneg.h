#ifndef SPELL_LLVM_NONNEG_H
#define SPELL_LLVM_NONNEG_H

#include "spell.h"

// 添え字が 0 以上だと証明する、LLVM 出力器専用の解析。証明できた添え字は
// 負添え字の補正だけを省ける（範囲検査は変えない）。

// fn の本体を解析して結果を保持する。NULL なら結果を捨てる
void nonneg_analyze(Function* fn);

// access（ND_INDEX、または 1 バイト比較へ融合する str の添え字呼び出し）の
// 添え字が、到達するどの実行でも 0 以上なら真
bool nonneg_proven(const Node* access);

#endif
