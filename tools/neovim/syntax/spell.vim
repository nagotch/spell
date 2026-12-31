" Vim syntax file
" Language: spell
" Maintainer: nagotch

if exists("b:current_syntax")
  finish
endif

" コメント。`#[` は属性なのでコメントにしない
syntax keyword spellTodo contained TODO FIXME XXX
syntax match spellComment "#\%(\[\)\@!.*$" contains=spellTodo
syntax region spellAttribute start="#\[" end="\]" contains=spellString
syntax region spellComment start="/\*" end="\*/" contains=spellTodo

" キーワード（src/parse/tokenize.c の keywords[] と一致させる）
" Python の python.vim に寄せる: 文キーワードは Statement、in は Operator、
" 組み込み型は pythonBuiltin と同じ Function、True/False は Boolean
syntax keyword spellKeyword return if else elif while for break continue def class fn
syntax keyword spellKeyword in_str in_line yn
syntax keyword spellOperatorWord in
syntax keyword spellConstant true false
" 型の別名 `type 名前 = 型`。type は予約語ではないので、この形だけを拾う
syntax match spellKeyword "\<type\ze\s\+\h\w*\s*=[^=]"

" 関数定義・呼び出し
syntax match spellFuncDef "def\s\+\zs\h\w*"
syntax match spellFuncCall "\<\h\w*\ze\s*("

" dunder メソッド
syntax match spellDunder "__\h\w*__"

" 型（組み込み型は Python の builtin と同じ扱い、クラス名は Type）
syntax keyword spellBuiltinType int bool str
syntax match spellType "\<[A-Z][A-Za-z0-9_]*\>"

" 数値
syntax match spellNumber "\<0[xX][0-9a-fA-F_]\+\>"
syntax match spellNumber "\<0[bB][01_]\+\>"
syntax match spellNumber "\<\d\+\>"

" 文字列
" 実レキサ（src/parse/tokenize.c）と同じく `"` と `'` は同じ文字列。
" `"` 側を複数行にできるのは doc の三重引用符のため
syntax match spellEscape contained "\\."
syntax region spellString start=+"+ skip=+\\.+ end=+"+ contains=spellEscape
syntax region spellString start=+'+ skip=+\\.+ end=+'+ oneline contains=spellEscape
" f-string。式部 {...} の中には外側と同じ引用符の文字列も書けるので、
" 式部を丸ごと飲み込んで、そこで文字列が終わらないようにする
syntax region spellString start=+\<f"+ skip=+\\.+ end=+"+ oneline contains=spellEscape,spellInterp
syntax region spellString start=+\<f'+ skip=+\\.+ end=+'+ oneline contains=spellEscape,spellInterp
syntax region spellInterp contained transparent start=+{+ end=+}+ oneline contains=spellString

" 演算子・糖衣記号
syntax match spellOperator "->\|\.\.=\|\.\.\|<<\|>>\|++\|--\|&&\|||\|==\|!=\|<=\|>=\|+=\|-=\|\*=\|/=\|%=\|[-+*/%<>=!@^]"

" コメントは Python（treesitter）と同じ @comment の通り道に寄せる（step 141）
highlight default link spellComment @comment
highlight default link spellAttribute PreProc
highlight default link spellTodo Todo
highlight default link spellKeyword Statement
highlight default link spellOperatorWord Operator
highlight default link spellConstant Boolean
highlight default link spellBuiltinType Function
highlight default link spellType Type
highlight default link spellNumber Number
highlight default link spellString String
highlight default link spellEscape SpecialChar
highlight default link spellFuncDef Function
highlight default link spellFuncCall Function
highlight default link spellDunder Special
highlight default link spellOperator Operator

let b:current_syntax = "spell"
