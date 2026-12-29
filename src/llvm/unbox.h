#pragma once

#include "spell.h"

// 小さい value class を箱に入れず値で持つための解析（LLVM バックエンド専用）。
//
// 対象は、フィールドが int / inf / float / bool だけで、プログラムのどこでも
// 実体が初期化の後にその場で書き換えられない 1 語の value class。
// 構築中は self フィールドへの直接アクセスだけを許す。構築後に書き換えが
// 無ければ、実体を指す別名（借用・ループ変数・退避スロット）と値の複製は
// 区別できない。その場で書き換える可能性があれば、従来どおり箱に入れる。
//
// 出力を始める前に unbox_analyze を 1 回呼ぶ

void unbox_analyze(Function* prog, Function* main_fn, Function* prelude_init, Function* user_init);

bool unbox_type(Type* type);
bool unbox_class(Class* klass);

// 値で持つクラスの __init__ か。これだけは self を実体の場所として受け取る
bool unbox_is_init(const Function* fn);

// 解析が書き換えを調べた関数か。調べていない関数を出力してはいけない
bool unbox_visited(const Function* fn);
