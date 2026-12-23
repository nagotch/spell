#!/bin/bash

cd "$(dirname "$0")"

make -C ../src
SPELL=../src/spell

# spell でコンパイルして実行ファイルを作る（$1 = 出力名、$2 = ソース）
compile_spell() {
    "$SPELL" -S -o "$1" "$2" && cc -o "$1" "$1.s" funcs.o
}

tests=()

error_tests=()

cc -c -o funcs.o funcs.c

one_test() {
    IFS='|' read -r input expected <<< "${tests[$1]}"
    i=$(printf '%03d' $1)
    printf '%s' "$input" > tmp$i.sp
    compile_spell tmp$i tmp$i.sp
    ./tmp$i > /dev/null
    exit_code=$?
    if [ "$exit_code" != "$expected" ]; then
        echo $i test failed, input $input, expected $expected, result $exit_code. > result$i
    else
        echo $i test passed. > result$i
    fi
    rm tmp$i tmp$i.s tmp$i.sp
}

one_error_test() {
    local test_case="${error_tests[$1]}"
    local input="${test_case%|*}"
    local expected="${test_case##*|}"
    printf '%s' "$input" > etmp.sp
    "$SPELL" -S -o etmp etmp.sp 2> etmp.err
    exit_code=$?
    if [ "$exit_code" = "1" ] && grep -q "$expected" etmp.err; then
        echo "error test passed, input $input" > /dev/null
    else
        echo "erorr test failed, input $input, exit $exit_code."
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -rf -f etmp.sp etmp.err etmp.s
}

run_suite() {
    cp $1 suite_all.sp
    compile_spell suite suite_all.sp
    ./suite > suite.out
    exit_code=$?
    if [ "$exit_code" != "0" ] || ! grep -q done suite.out; then
        echo "suite $1 failed"
        cat suite.out
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f suite_all.sp suite suite.s suite.out
}

run_selfcheck() {
    cp test_selfcheck.sp suite_all.sp
    compile_spell suite suite_all.sp
    ./suite > suite.out
    exit_code=$?
    if [ "$exit_code" != "1" ]; then
        echo "selfchek failed"
        cat suite.out
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f suite_all.sp suite suite.s suite.out
}

# 実行時エラーのテスト（step 112）: コンパイルは通り、実行すると
# 終了コード 1 で stderr に断片を含むメッセージを出して終わること
one_runtime_error_test() {
    printf '%s' "$1" > rtmp.sp
    compile_spell rtmp_prog rtmp.sp
    ./rtmp_prog > rtmp.out 2> rtmp.err
    exit_code=$?
    if [ "$exit_code" = "1" ] && grep -q "$2" rtmp.err; then
        echo "runtime error test passed" > /dev/null
    else
        echo "runtime error test failed: $1, exit $exit_code"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -rf rtmp.sp rtmp_prog rtmp_prog.s rtmp.out rtmp.err
}

one_io_test() {
    : > io_all.sp
    echo "$1" >> io_all.sp
    compile_spell io_prog io_all.sp
    printf '%b' "$2" | ./io_prog > io_out.txt
    printf '%b' "$3" > io_expected.txt
    if ! cmp -s io_expected.txt io_out.txt; then
        echo "io test failed: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -rf io_all.sp io_prog io_prog.s io_out.txt io_expected.txt
}

n=${#tests[@]}

for i in "${!tests[@]}"; do
    one_test $i &
done
wait

fail_count=0
for i in "${!tests[@]}"; do
    i=$(printf '%03d' $i)
    if grep -q failed result$i; then
        fail_count=$((fail_count+1))
        cat result$i
    fi
    rm result$i
done

for i in "${!error_tests[@]}"; do
    one_error_test $i
done

run_suite test_expr.sp
run_suite test_stmt.sp
run_suite test_func.sp
run_suite test_array.sp
run_suite test_zip.sp
run_suite test_class.sp
run_suite test_str.sp
run_suite test_exchange.sp
run_selfcheck
:
:
:
:
:
:
:
:
:
:
:
:
:
:
:
:
:
:
:
# step 107: 一括読み（バッファ＋カーソル）。振る舞いが getchar 実装と
# 一致すること（空白の読み飛ばし・終端1文字の消費・EOF 境界）
:
:
:
:
:
:
:
:
:
:
:
:
# step 62: >> の複数対象（左から順に in を代入する。空白区切り・改行区切り）
:
:
:
:
# step 131: 入力修飾子 `-`（読んだ値から1を引く。v0 由来で正規形は
# `-= 1` への展開）。スカラーは修飾なしと混在でき、座標読み
# （1始まり→0始まり）が1行で書ける。個数形は全要素を読んでから引く
:
:
:
:
:
:
:
:
:
:
:
# step 146: << の複数値形。同じ行に式を続けると空白区切りで出力する
# （print(f"{a} {b}") と同じ）。区切りは貪欲な式パースで決まるため、
# `<< a + b` は1つの式のまま。文字列化は f 文字列の埋め込みと同じ
:
:
:
:
:
:
# step 152: `in` が所属判定の演算子になったため、値の後に「入力の
# in」を続ける形（旧 `<< a in`）は右辺のない形としてエラーになる。
# 入力の in を << の値として使う意図は、先頭に置く形で固定する
:
# step 151: print / << の sep・end オプション。sep で値をつなぎ、
# end で末尾（既定は改行）を差し替える。print も複数値を取れる
:
:
:
:
:
:
:
:
:
# step 151 修正: 引数式の評価はソース順（値→sep・end の書かれた順）
# で全て終わってから出力が始まる。各式の評価は1回ずつ
:
:
:
# step 151 修正の既知の差: 値の文字列化（__str__）は引数式の評価の
# 段階で起きるため、その副作用は sep・end の式より先に起きる
# （CPython では変換は出力時。この順序を仕様として固定する）
:
:
# step 151 修正: 利用者定義 print では、名前つき引数の形は従来どおり
# 代入式の位置引数として渡る（後に位置引数が続く形も含む）
:
# step 153: グリッド移動の方向定数 DIR4 / DIR8（prelude のグローバル
# 定数）。第0成分が行方向・第1成分が列方向、(1, 0) から反時計回り（画面上の見た目）
:
:
# 3x3 の各セルから範囲内の隣接セルを数える（DIR4 は 24、DIR8 は 40）
:
# 束縛したコピーを書き換えても定数そのものは汚れない（値意味論）
:
# Pos2 との加算（BFS の now + dir の形）と、同じ型での利用者グローバル
# による上書き（利用者側の初期化が後に走るため利用者側が勝つ）
:
:

# step 183: ユーザー側の初期化が間接的に DIR4 を読み、参照型の要素を保持する。
:

    cat > dir183.sp <<'SPEOF'
def unreachable() -> int { return DIR4.len + DIR8.len; }
def main() { return 0; }
SPEOF
    if ! "$SPELL" -S -o dir183 dir183.sp ||
            grep -Eq '\[rip \+ spell_g_DIR[48]\]' dir183.s; then
        echo "step 183: unused direction array initialization was emitted"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))

    cat > dir183.sp <<'SPEOF'
def len8() -> int { return DIR8.len; }
def main() { f = len8; print(f()); }
SPEOF
    if ! compile_spell dir183 dir183.sp ||
            grep -Eq '\[rip \+ spell_g_DIR4\]' dir183.s ||
            ! out=$(./dir183) || [ "$out" != "8" ]; then
        echo "step 183: direction arrays were not selected independently"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f dir183.sp dir183.s dir183
# step 154: 文頭の単独の Y / N は Yes / No 出力の糖衣（<< "Yes" /
# << "No" と等価）。直後が文の終わりの場合だけが対象で、それ以外
# の位置では従来どおり変数として扱われる
:
:
:
:
:
:
# step 152: 所属判定 `in` / `not in`。`x in a` は `a.__contains__(x)`
# への展開で、配列（== の線形走査）・文字列（部分文字列）・Dict
# （キーの有無）に効く。利用者クラスの `__contains__` にも効く
:
:
:
:
:
# step 152: 評価はメソッド呼び出しの作法どおり「容器→値」の順で
# 各1回（__contains__ への展開のため。この順序を仕様として固定）
:
# step 152: 連鎖は `==` と同じ段の中で効く（Python と同じく各辺が
# 隣同士の比較になる）。`<` の段とは混ざらない（既存の `==` と
# `<` の関係と同じ）
:
:
:
:
:
:
:
:
:
:
:
:
# step 114 / step 272: 添え字の範囲外（実行時に決まる形）は実行時エラー
:
:
:
:
:
:
:
:
# step 145: str への添字代入の範囲外と、空文字列の代入は実行時エラー
:
:
:
:
:
# step 150: frac の実行時エラー（分母0・0での除算・桁あふれ）
:
:
:
:
:
:
:
# step 150 修正: 正規形が表現できない int 最小値の形は桁あふれエラー
:
:
# step 150: frac と `//` の出力
:
:
# step 150 修正: int 最小値が絡む frac の構築と decimal
:
:
:
:
:
:
# step 176: 端点、ゼロ、末尾が 0 の負数と、独立した変換結果
:
# キャッシュ付き配列ヘッダでも文字列の長さと内容が正しい
:
# str([char]) が利用者定義の関数へ解決される場合
:
# step 203: 符号と端点、引数の一度だけの評価、同じ stdout 内での順序。
:
:
:
:
# step 214: 空文字列と埋め込み NUL を含む出力をバイト単位で確認する。
step214_source='def main() { a: [char] = [65, 0, 255, 10, 66]; putchar(62); print_str(""); print_str(str(a)); print(42); print("end", end="!"); }'
:
:

# step 117: [int] の print は専用経路（要素ごとの __str__ を
# 経ない）へ振り替える。出力が従来とバイト単位で同一であること
:
:
:
:
# print の引数は二重評価しない（inf 引数・[int] 引数の変換が次の引数を
# 巻き込まないこと。g の副作用は1回だけ現れる）
:
# step 117: [int] の print が専用経路へ振り替わっていること（生成
# asm が __print_int_array を呼ぶ）。他の型の print では呼ばれない
one_intprint_test() {
    printf '%s' "$1" > ipchk.sp
    "$SPELL" -S -o ipchk ipchk.sp
    # 呼び出しはスタック調整の分岐で2行に分かれるため、件数では
    # なく有無（yes = 呼ばれる / no = 呼ばれない）で見る
    got=$(grep -Ec 'call spell_f___print_int_array([[:space:]]|$)' ipchk.s)
    ok=0
    if [ "$2" = "yes" ] && [ "$got" -ge 1 ]; then ok=1; fi
    if [ "$2" = "no" ] && [ "$got" = "0" ]; then ok=1; fi
    if [ "$ok" != "1" ]; then
        echo "intprint test failed: calls=$got want=$2: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f ipchk.sp ipchk.s
}

one_intprint_test "def main() { a = [1, 2, 3]; print(a); return 0; }" yes
one_intprint_test "def main() { a = [1, 2, 3]; print(a, \"x\"); return 0; }" no
:
# step 60: 短絡評価と連鎖比較の副作用回数（中間項はちょうど1回だけ評価される）
:

# ドライバ層（step 59）のテスト。引数・標準出力・標準エラー・終了コードを
# 別々に照合する。$1=ソース $2=期待する標準出力 $3=期待する標準エラー
# $4=期待する終了コード 残り=プログラムへの引数
one_driver_test() {
    printf '%s' "$1" > drv.sp
    compile_spell drv drv.sp
    local expected_out="$2" expected_err="$3" expected_code="$4"
    shift 4
    ./drv "$@" > drv.out 2> drv.err
    local code=$?
    printf '%b' "$expected_out" > drv.expout
    printf '%b' "$expected_err" > drv.experr
    if [ "$code" != "$expected_code" ] || ! cmp -s drv.expout drv.out || ! cmp -s drv.experr drv.err; then
        echo "driver test failed: $1 (exit $code)"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f drv.sp drv drv.s drv.out drv.err drv.expout drv.experr drv_data.txt
}

# 到達可能性（step 63）: 生成された asm に、入口から辿れる関数と使う
# ヘルパだけが含まれることを見る。$1=ソース $2=含まれるラベル断片
# $3=含まれてはいけないラベル断片
one_reach_test() {
    printf '%s' "$1" > reach.sp
    local want=$2 reject=$3
    "$SPELL" -S -o reach reach.sp
    reach_src=reach.s
    if ! grep -q "$want" $reach_src || grep -q "$reject" $reach_src; then
        echo "reach test failed: $1 (want: $want, reject: $reject)"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f reach.sp reach.s
}

# NASM 変換（AtCoder 提出経路）の回帰ガード: 生成 asm を nasm2gas.py で
# 変換した結果に、GAS 専用ディレクティブが残っていないことを見る。
# step 104 の .data 追加で .quad / .byte / .balign が未変換のまま残り
# AtCoder で CE になった事故の再発防止（nasm 本体は要らない検査）
one_nasm_test() {
    printf '%s' "$1" > nasmchk.sp
    if ! "$SPELL" -S -o nasmchk nasmchk.sp ||
       ! python3 ../tools/nasm2gas.py nasmchk.sp < nasmchk.s > nasmchk.asm; then
        echo "nasm test failed: compilation or conversion failed: $1"
        fail_count=$((fail_count+1))
    elif [[ -n "$2" ]] &&
         { ! grep -Fxq "extern $2" nasmchk.asm ||
           ! grep -Eq "^[[:space:]]*call $2 wrt [.][.]plt$" nasmchk.asm; }; then
        echo "nasm test failed: missing external call to $2: $1"
        fail_count=$((fail_count+1))
    elif [[ -n "$3" ]] &&
         { ! grep -Fxq "extern $3" nasmchk.asm ||
           ! grep -Fq "[rel $3 wrt ..got]" nasmchk.asm; }; then
        echo "nasm test failed: missing GOT reference to $3: $1"
        fail_count=$((fail_count+1))
    elif grep -Eq '^[[:space:]]*\.(quad|byte|balign|data|bss|text|zero|global|intel_syntax|section)\b' nasmchk.asm; then
        echo "nasm test failed: GAS directive left unconverted: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f nasmchk.sp nasmchk.s nasmchk.asm
}

one_nasm_test "g = \"global\"; def main() { s = \"hello\"; e = \"\"; t = f\"v={1}\"; print(s + t + e + g); return 0; }"
# step 114: 添え字の範囲確認（スタブへの条件ジャンプを含む形）も
# NASM 変換で壊れないこと
one_nasm_test "def main() { a = [1, 2, 3]; i = 1; print(a[i] + a[-1] + a[2]); return 0; }"
# step 135: 内包表記の集約融合形（蓄積ループ＋空チェックの添え字
# スタブ）も NASM 変換で壊れないこと
one_nasm_test "def main() { a = [1, 2, 3]; print([x * 2 x@a].sum()); print([x x@a].min()); return 0; }"
# step 208: 1バイト置換と汎用経路が同居する生成形。
one_nasm_test 'def main() { print("aba".replace("a", "x"), "aba".replace("ab", "")); }'

# step 207: 整数配列の等値比較から libc を呼び出す。
one_nasm_test 'def main() { print([1, -2] == [1, -2]); }' memcmp

# step 213: 文字列の順序比較から libc を呼び出す。
one_nasm_test 'def main() { print("ab" < "abc"); }' memcmp

# step 214: fwrite の PLT 呼び出しと stdout の GOT 参照。
one_nasm_test "$step214_source" fwrite stdout

# step 209: 単一 int 要素の乗算から生成した充填ループ。
one_nasm_test "def main() { a = [7] * 4; print(a.sum()); }"

# step 217: 数値出力だけの入口と、標準グローバルを使う生成形。
one_nasm_test 'def main() { print(42); }'
one_nasm_test 'def main() { for c in "ab" { print(c); } print(f"max={__frac_max}"); }'

# step 142: debug モードの実行時エラー位置表示。--debug でコンパイル
# したプログラムが、終了コード 1 で「（ファイル名: 行行目）」を含む
# メッセージを出すこと。submit（既定）で位置が出ないことも含めて、
# 既存の one_runtime_error_test 群が従来どおり通るのが submit 側の
# 担保（生成アセンブリのバイト同一性は別途ベンチで確認している）
one_debug_location_test() {
    printf '%s' "$1" > dtmp.sp
    "$SPELL" --debug -S -o dtmp dtmp.sp && cc -o dtmp_prog dtmp.s funcs.o
    ./dtmp_prog > dtmp.out 2> dtmp.err
    exit_code=$?
    if [ "$exit_code" = "1" ] && grep -q "$2" dtmp.err; then
        echo "debug location test passed" > /dev/null
    else
        echo "debug location test failed: exit $exit_code"
        cat dtmp.err
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -rf dtmp.sp dtmp.s dtmp_prog dtmp.out dtmp.err
}

one_debug_location_test $'def f(a: [int], i: int) -> int {\n    return a[i];\n}\ndef main() {\n    a = [10, 20, 30];\n    print(f(a, 9));\n    return 0;\n}' "（dtmp.sp: 2行目）"
one_debug_location_test $'def main() {\n    a: inf = INF;\n    b: inf = a - a;\n    return 0;\n}' "（dtmp.sp: 3行目）"

# 空の実操作は、確保前と使い切った後の両方で専用エラーになる。
one_debug_empty_test() {
    printf '%s' "$1" > dtmp.sp
    if "$SPELL" --debug -S -o dtmp dtmp.sp && cc -o dtmp_prog dtmp.s funcs.o; then
        ./dtmp_prog > dtmp.out 2> dtmp.err
        exit_code=$?
    else
        exit_code=0
    fi
    if [ "$exit_code" != 1 ] || ! grep -q "空の $2" dtmp.err || ! grep -q '（prelude.sp: [0-9]*行目）' dtmp.err; then
        echo "debug empty test failed: $1 (exit $exit_code)"
        cat dtmp.err
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f dtmp.sp dtmp.s dtmp_prog dtmp.out dtmp.err
}
for operation in 'h.pop()' 'h.peek()' 'x <- h'; do
    one_debug_empty_test "def main() { h = Heap<int>(); $operation; }" Heap
    one_debug_empty_test "def main() { h = Heap<int>(); h.push(7); h.pop(); $operation; }" Heap
done
for operation in 'q.pop_back()' 'q.pop_front()' 'q.front()' 'q.back()' 'x <- q' 'q -> x'; do
    one_debug_empty_test "def main() { q = Deque<int>(); $operation; }" Deque
    one_debug_empty_test "def main() { q = Deque<int>(); q.push_back(7); q.pop_front(); $operation; }" Deque
done
    printf '%s' 'def main() { h = Heap<int>(); h.push(9); h.push(3); q = Deque<int>(); q.push_back(4); q.push_front(2); print(h.peek(), h.pop(), h.pop(), q.front(), q.back(), q.pop_front(), q.pop_back()); }' > dtmp.sp
    if ! "$SPELL" --debug -S -o dtmp dtmp.sp || ! cc -o dtmp_prog dtmp.s funcs.o || ! ./dtmp_prog > dtmp.out 2> dtmp.err || [ "$(cat dtmp.out)" != '3 3 9 2 4 2 4' ]; then
        echo 'debug nonempty containers test failed'
        cat dtmp.err
        fail_count=$((fail_count+1))
    fi
    rm -f dtmp.sp dtmp.s dtmp_prog dtmp.out dtmp.err
n=$((n+1))

# step 142: debug() の振る舞い。debug モードでは stderr へ print と
# 同じ形で出し（引数の副作用も評価される）、submit モードでは文が
# 引数の評価ごと消えること
one_debug_call_test() {
    printf '%s' "$1" > dtmp.sp
    "$SPELL" --debug -S -o dtmp dtmp.sp && cc -o dtmp_prog dtmp.s funcs.o
    ./dtmp_prog > dtmp.out 2> dtmp.err
    printf '%b' "$2" > dtmp.err_expected
    printf '%b' "$3" > dtmp.out_expected
    if ! cmp -s dtmp.err_expected dtmp.err || ! cmp -s dtmp.out_expected dtmp.out; then
        echo "debug call test (debug mode) failed: $1"
        fail_count=$((fail_count+1))
    fi
    "$SPELL" -S -o dtmp dtmp.sp && cc -o dtmp_prog dtmp.s funcs.o
    ./dtmp_prog > dtmp.out 2> dtmp.err
    printf '%b' "$4" > dtmp.out_expected
    if [ -s dtmp.err ] || ! cmp -s dtmp.out_expected dtmp.out; then
        echo "debug call test (submit mode) failed: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -rf dtmp.sp dtmp.s dtmp_prog dtmp.out dtmp.err dtmp.out_expected dtmp.err_expected
}

one_debug_call_test "def g() -> int { print(100); return 7; } def main() { debug(1); debug(\"x\"); debug([1, 2]); debug(g()); print(9); return 0; }" "1\nx\n1 2\n7\n" "100\n9\n" "9\n"

# step 179: 未到達の関数と submit の debug 引数に固有のバイト列を
# 出さず、初期化・ラムダ・特殊化メソッド・f-string の参照は残す。
one_str_literal_reach_test() {
    cat > litreach.sp <<'EOF'
g = "global"
def unused() -> str { return "DEAD179"; }
class Box<T> {
    v: T;
    def __init__(self, v: T) { self.v = v; }
    def text(self) -> str { return "generic"; }
}
def main() {
    f = () -> str => "lambda";
    b = Box(1);
    print(f"{g}/{f()}/{b.text()}");
    debug("DBG179");
}
EOF
    local dead_bytes='.byte 68, 69, 65, 68, 49, 55, 57'
    local debug_bytes='.byte 68, 66, 71, 49, 55, 57'
    printf 'global/lambda/generic\n' > litreach.expected
    printf 'DBG179\n' > litreach.debug_expected
    if "$SPELL" -S -o litreach litreach.sp &&
            ! grep -Fq "$dead_bytes" litreach.s &&
            ! grep -Fq "$debug_bytes" litreach.s &&
            cc -o litreach litreach.s funcs.o &&
            ./litreach > litreach.out 2> litreach.err &&
            cmp -s litreach.expected litreach.out && [ ! -s litreach.err ] &&
            "$SPELL" --debug -S -o litreach litreach.sp &&
            ! grep -Fq "$dead_bytes" litreach.s &&
            cc -o litreach litreach.s funcs.o &&
            ./litreach > litreach.out 2> litreach.err &&
            cmp -s litreach.expected litreach.out &&
            cmp -s litreach.debug_expected litreach.err; then
        :
    else
        echo "string literal reachability test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f litreach litreach.{sp,s,out,err,expected,debug_expected}
}

one_str_literal_reach_test

# step 199: 比較用の共有リテラルは一時配列や str の構築を必要としない。
    cat > littemp199.sp <<'EOF'
def matches199(s: str) -> bool { return s == "abc"; }
def main() { print(matches199("abc"), matches199("abd")); }
EOF
    if ! compile_spell littemp199 littemp199.sp ||
        ! littemp_output=$(./littemp199) || [ "$littemp_output" != "true false" ] ||
        ! awk '
            /^class[$]str\.__init__[^:]*:$/ { constructor = 1 }
            /^[.]global / { fn = 0 }
            /^spell_f_matches199:$/ { fn = 1; found = 1 }
            fn && $1 == "call" && $2 ~ /^(malloc|__rt_spell_free_array)$/ { temporary = 1 }
            END { exit !(found && !temporary && !constructor) }
        ' littemp199.s; then
        echo "step 199 shared string literal temporary test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f littemp199 littemp199.{sp,s}

# step 179: 融合 f-string だけが参照する断片とゼロ表記もリンクできる
:

# step 142: debug() の型エラーは submit でも検出されることと、
# --debug と --submit の同時指定がエラーになること
one_debug_flag_test() {
    printf '%s' "def main() { debug(1, 2); return 0; }" > dtmp.sp
    "$SPELL" -S -o dtmp dtmp.sp 2> dtmp.err
    if [ "$?" = "0" ] || ! grep -q "引数は1個" dtmp.err; then
        echo "debug flag test failed: submit accepted debug(1, 2)"
        fail_count=$((fail_count+1))
    fi
    printf '%s' "def main() { return 0; }" > dtmp.sp
    if "$SPELL" --debug --submit -S -o dtmp dtmp.sp 2> /dev/null; then
        echo "debug flag test failed: --debug --submit accepted"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -rf dtmp.sp dtmp.s dtmp.err
}

one_debug_flag_test

# step 143: トップレベルのループ変数もループのスコープにする
# （関数内と同じ step 102 の意味論）。同名を違う要素型で再利用
# でき、入れ子では覆い隠しされ、同名グローバルはループ後に
# 元の値で見える。step 193 以降、本体と外側で共有する変数は
# ループの前で束縛する。
:
:
:
:
:
:

# step 143: ループ後のループ変数と、for...else の else 側からの
# 参照は未定義エラーになること
one_toplevel_loop_error_test() {
    printf '%s' "$1" > dtmp.sp
    if "$SPELL" -S -o dtmp dtmp.sp 2> dtmp.err; then
        echo "toplevel loop error test failed: compiled successfully: $1"
        fail_count=$((fail_count+1))
    elif ! grep -q "は定義されていません" dtmp.err; then
        echo "toplevel loop error test failed: unexpected error: $1"
        cat dtmp.err
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -rf dtmp.sp dtmp.s dtmp.err
}

one_toplevel_loop_error_test $'a = [1, 2]\ni@a:\n    print(i)\nprint(i)\n'
one_toplevel_loop_error_test $'a = [1, 2]\ni@a:\n    print(i)\nelse:\n    print(i)\n'

# step 193: 大域の更新、型推論と型注釈による遮蔽、入力と再入力。
:
:
:
:
:
:
:
:

# step 155: TESTCASE / @@ セクション。マーカー以降のトップレベル文が
# ケース本体（合成関数 __spell_testcase）になり、マーカー位置で
# T を読んで T 回呼ばれる。ローカル変数はケースごとにまっさらに
# なり、マーカー前のグローバルへの書き込みはケースをまたいで残る
:
:
:
:
:
:
:
:

# step 156: 分解代入。Pos2 / Pos3 は静的に、配列は実行時に長さを
# 検査して要素を対象へ配る。対象は括弧グループで任意の深さに
# 入れ子にでき、`_` は捨て専用。分解対象の式は1回だけ評価される
:
:
:
:
:
:
:
:
:
:
:
:
:
:
:
# step 156 (Luna レビュー裁定): `_` の繰り返しは正常系。単独代入で
# 定義した `_` は通常の変数で、複数代入の捨て葉に上書きされない
:
:

# step 157: タプル型。`(式, ...)` は構造的なタプル、Pos リテラルは
# `{x, y}` へ移行し、`{k: v}` は Dict リテラル。タプルは定数添え字・
# 要素ごとの等価・辞書順・ハッシュ合成を持ち、値セマンティクスで
# 束縛コピーされる
:
:
:
:
:
:
:
:
:
:
:

# step 157 修正 (Luna レビュー P2): 配列の中のタプルも値セマンティクス
# どおり再帰的にコピー・解放されること。コピーの独立性と、unpack・
# 多重代入の付け替えをまたいだ正しさを見る
:
:
# step 158: 異なるタプル型の配列を2つソートしても実体化シンボルが
# 衝突しないこと（修正前はどちらも array$unknown.sort になって
# アセンブルが重複定義で失敗した。Library Checker 検証で発見）。
# 入れ子タプルの鏡像形と、要素数の違うタプルキー Dict の同居も見る
:
:
# step 158 追加修正（Luna レビュー）: クラス型ラベルに型種接頭辞
# class$ を付け、型種をまたいでも単射にした。class tuple_0 の
# 解放ヘルパ __rt_spell_free_class$tuple_0 とタプル型の解放ヘルパ
# __rt_spell_free_tuple_0 が衝突しないこと（修正前は重複定義で
# アセンブル失敗）。atuple_0 と配列内タプルのコピー・解放も同様
:
:
# 宣言可能な小文字クラス名（tuple / var / addr / void / char /
# unknown のジェネリッククラス）が、タプル sort・配列 sort・
# 関数型の実体化と同居しても衝突しないこと。fn / class は
# キーワード、array / int / str / bool は prelude 定義済みで
# 宣言自体が弾かれる
:

# step 159: ループ分解と `.enum`。要素（タプル・Pos2 / Pos3・配列）を
# 本体の先頭で分解代入し、葉はループスコープの新規ローカルになる。
# `.enum` は添字（0始まり）と要素の組を渡す。内包表記でも同じ形が使える
:
:
:
:
:
:
:
# step 160: ループ分解の葉は単独ループ変数と同じ借用。要素経由の
# 書き換えは即座に届き、葉への代入（再束縛・複合代入）は本体の
# 末尾と break / continue の直前に再構成して書き戻す。append /
# 矢印で伸ばすだけの形は単独形と同じく書き戻されない
:
:
:
:
# 内包表記の葉は要素のスナップショットの成分を借りるため、要素
# 経由の書き換えは単独変数形と同じく元の容器へは届かない
:
# step 160 Luna レビュー P2: 借用葉を return しても、返却境界で値が
# コピーされるため、元の容器が解放された後に確保を挟んでも
# ダングリングしない（enum 経由・通常分解の両方）
:
# 借用葉のコンテナ保存とラムダ捕捉もスナップショットで、保存後に
# 元の容器を書き換えて確保を挟んでも値は保たれる
:
# step 163: memo def（自動メモ化）。注釈なしの fib（引数・戻り値は
# int 既定）、複数引数、str 引数、タプル引数、引数なし、void、
# 副作用が2回目以降は実行されないこと、配列・str 戻り値が
# 呼び出し側の書き換えで汚れないこと、`memo` を変数名・関数名に
# 使う既存の形が壊れないこと
:
:
:
:
:
:
:
:
:
:
# step 163 Luna レビュー P2: bool 引数（__hash__ はあるが __eq__ が
# 無く、等価はスカラ比較）と mint99・frac の値クラス引数もキーに
# 使えること。合成名（__memo_impl_ 等）と同名の利用者定義があっても
# 衝突しないこと。キャッシュヒット時の探査が1回だけであること
# （副作用のある __hash__ の呼び出し回数で固定: ミスは探査+格納で
# 2回、ヒットは1回）
:
:
:
:
# step 159 Luna レビュー P3: 内包表記の反復対象で生まれた同名ローカルの
# 退避が固定長64件だと、65件目以降が名前を失ったまま復元されなかった。
# 65個のループ変数と同名ローカルで、内包表記の後も全て読めることを固定
comp65_leaves=""
comp65_iter=""
comp65_read=""
comp65_out=""
for i in $(seq 0 64); do
    if [ -n "$comp65_leaves" ]; then
        comp65_leaves="$comp65_leaves, "
        comp65_iter="$comp65_iter, "
        comp65_read="$comp65_read "
        comp65_out="$comp65_out "
    fi
    comp65_leaves="${comp65_leaves}a$i"
    comp65_iter="${comp65_iter}(a$i = $((i + 10)))"
    comp65_read="${comp65_read}a$i"
    comp65_out="${comp65_out}$((i + 10))"
done
:

# step 111: レジスタ割り当てが効いている形の生成アセンブリ確認。
# 熱いループ変数がある関数では、callee-saved の退避（mov [rbp-N], rbx
# など）が main の中に現れるはず
one_regalloc_test() {
    printf '%s' "$1" > regchk.sp
    "$SPELL" -S -o regchk regchk.sp
    awk '/^main:/{f=1; print; next} f && /^[A-Za-z_.$][A-Za-z0-9_.$]*:/{exit} f' regchk.s > regchk_main.s
    if ! grep -Eq 'mov \[rbp-[0-9]+\], (rbx|r12|r13|r14|r15)' regchk_main.s; then
        echo "regalloc test failed: no callee-saved save in main: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f regchk.sp regchk.s regchk_main.s
}

one_regalloc_test "def main() { s = 0; i = 0; while (i < 100) { s = s + i; i = i + 1; } return s % 7; }"

# step 113: グローバルのレジスタ昇格の生成アセンブリ確認。
# $1=プログラム $2=入口関数のラベル $3=グローバル名 $4=want(1=昇格するはず)
one_gpromote_test() {
    printf '%s' "$1" > gpchk.sp
    "$SPELL" -S -o gpchk gpchk.sp
    awk -v lbl="^$2:" '$0 ~ lbl {f=1; print; next} f && /^[A-Za-z_.$][A-Za-z0-9_.$]*:/{exit} f' gpchk.s > gpchk_fn.s
    if grep -Eq "mov (rbx|r12|r13|r14|r15), \[rip \+ spell_g_$3\]" gpchk_fn.s; then
        got=1
    else
        got=0
    fi
    if [ "$got" != "$4" ]; then
        echo "gpromote test failed: $3 promoted=$got want=$4: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f gpchk.sp gpchk.s gpchk_fn.s
}

# トップレベル形（入口は main）: 熱い配列グローバルが昇格する
one_gpromote_test "g = [1, 2, 3]; s = 0; i@50: j@50: s = s + g[0] + g[1] + g[2] + g[0] + g[1] + g[2]; print(s);" "main" "g" 1
# def main がある形では __spell_init が昇格先になる
one_gpromote_test "g = [1, 2, 3]; s = 0; i@50: j@50: s = s + g[0] + g[1] + g[2] + g[0] + g[1] + g[2]; def main() { print(s); return 0; }" "__spell_init" "g" 1
# 2関数で共有するグローバルは昇格しない
one_gpromote_test "g = [1, 2, 3]; s = 0; i@50: j@50: s = s + g[0] + g[1] + g[2] + g[0] + g[1] + g[2]; def peek() -> int { return g[0]; } print(s + peek());" "main" "g" 0
# append の対象は昇格しない
one_gpromote_test "adj = []; i@50: adj.append(i); s = 0; x@adj: s = s + x; print(s);" "main" "adj" 0
# アドレスを取るグローバルは昇格しない
one_gpromote_test "g = 0; p = &g; i@50: j@50: *p = *p + g; print(g);" "main" "g" 0
# 入口関数が本体から呼ばれるプログラムでは昇格しない
one_gpromote_test "g = [1, 2, 3]; s = 0; i@50: j@50: s = s + g[0] + g[1] + g[2] + g[0] + g[1] + g[2]; def caller() { main(); } def main() { print(s); return 0; }" "__spell_init" "g" 0
# 昇格したグローバルの付け替え（ドロップ対象外のまま、付け替え時の古い値の
# 解放だけがレジスタ経由になる）の意味論: t156 と同じ計算をグローバルで
:

# step 115: ループ変数の値域証明。証明できる添え字は生成 asm で
# 範囲確認（スタブへの条件ジャンプ）が消え、常に範囲外だと示せる
# 形はコンパイルエラー、一部だけ外れうる形は実行時確認が残る。
# $1=プログラム $2=関数ラベル $3=その関数内の確認ジャンプ数
one_rangeproof_test() {
    printf '%s' "$1" > rpchk.sp
    n=$((n+1))
    if ! "$SPELL" -S -o rpchk rpchk.sp; then
        echo "rangeproof test failed: compilation failed: $1"
        fail_count=$((fail_count+1))
        rm -f rpchk.sp rpchk.s
        return
    fi
    awk -v lbl="^$2:" '$0 ~ lbl {f=1; print; next} f && /^[A-Za-z_$][A-Za-z0-9_.$]*:/{exit} f' rpchk.s > rpchk_fn.s
    got=$(grep -cE 'j(ae|ge) __rt_spell_index_error' rpchk_fn.s)
    if [ ! -s rpchk_fn.s ] || [ "$got" != "$3" ]; then
        echo "rangeproof test failed: label=$2 jumps=$got want=$3: $1"
        fail_count=$((fail_count+1))
    fi
    rm -f rpchk.sp rpchk.s rpchk_fn.s
}

# カウンタ形: i@a.len の a[i] は確認が消える
one_rangeproof_test "def main() { a = [1, 2, 3]; s = 0; i@a.len: s = s + a[i]; print(s); return 0; }" "main" 0
# 範囲形: i@0..a.len の読み書きとも消える
one_rangeproof_test "def main() { a = [1, 2, 3]; i@0..a.len: a[i] = a[i] + 1; print(a.len); return 0; }" "main" 0
# D の形: 長さ n+1 の配列へ j と j+1（j@n）が届く。末尾の
# ループ外の添え字もコピーした固定長から証明できる
one_rangeproof_test "def main() { n = 5; dp = [9] * (n + 1); ndp = dp; j@n: ndp[j + 1] = dp[j]; print(ndp[n]); return 0; }" "main" 0
# 降順形: i@a.len..0 の a[i] も消える
one_rangeproof_test "def main() { a = [1, 2, 3]; s = 0; i@a.len..0: s = s + a[i]; print(s); return 0; }" "main" 0
# 本体で append すると長さが変わるため証明しない（確認が残る）
one_rangeproof_test "def main() { a = [1, 2, 3]; s = 0; i@a.len: { a.append(i); s = s + a[i]; } print(s); return 0; }" "main" 1
# 本体で短い配列に付け替えると証明しない（確認が残る）
one_rangeproof_test "def main() { a = [1, 2, 3]; s = 0; i@3: { a = [4, 5]; s = s + a[i]; } print(s); return 0; }" "main" 1
# step 252: 累積配列のループ内には境界検査を生成しない。
one_rangeproof_test 'def main() { print([1, 2, 3].cumsum); }' 'class[$]array[$]int[.]cumsum' 0
one_rangeproof_test 'def add(a: int, b: int) -> int { return a + b; } def main() { print([1, 2, 3].scan(add)); }' 'class[$]array[$]int[.]scan' 0
# step 238: i - 1 は正規化のみ。i - a.len は i に正規化できる。
one_rangeproof_test "def main() { a = [1, 2, 3]; s = 0; i@a.len: s = s + a[i - 1]; print(s); return 0; }" "main" 0
one_rangeproof_test 'def main() { a = [11, 22, 33]; for i in 0..a.len { print(a[i - a.len]); } }' main 0
one_rangeproof_test 'def main() { a = [11, 22, 33]; for i in a.len { a.append(44); print(a[i - 1], a[i - a.len]); } }' main 2
one_rangeproof_test 'def main() { a = [11, 22, 33]; for i in a.len { print(a[i - 2]); } }' main 0
one_rangeproof_test 'def main() { print("abc"[-3] == "a", "c" == "abc"[2]); }' main 0
one_rangeproof_test 'def main() { i = -1; print("abc"[i] == "c"); }' main 1
:
:
:
:
:
:
:
:
:
:
:
:
one_nasm_test 'def main() { a = [11, 22, 33]; for i in a.len { print(a[i - 1], a[i - a.len]); } print("abc"[-1] == "c"); }'
# 境界の変数を本体で書き換えると証明しない（確認が残る）
one_rangeproof_test "def main() { a = [1, 2, 3]; m = 3; s = 0; i@m: { s = s + a[i]; m = 2; } print(s); return 0; }" "main" 1
# 常に範囲外の形はコンパイルエラー（error_tests 配列の step 115 分）
# 一部だけ外れる形は実行時確認が残り、範囲外で実行時エラー。本体が
# 単文なら端の周の範囲外はコンパイルエラーになる（test_oob_warning.py）
:
# 値の確認: 負の添え字は正規化されて読める（a[-1] は末尾）
:
# 値の確認: D の形（j+1 への書き込み）
:
# 値の確認: 降順ループ
:
# 値の確認: 多段添え字（外側は証明、内側は従来どおり）
:
# 空の範囲のループは本体が動かないため、範囲外の添え字があっても
# コンパイルエラーにしない（実行もされない）
:
# step 115 修正: アドレスが逃げた変数は、利用者呼び出しでポインタ
# 経由に書き換えられうるため、呼び出しのたびに事実を落とす。
# `&a` の後で作った長さの事実が、f(q) を越えて残ると範囲外読みを
# 素通りさせてしまう（修正前は 9 の後にゴミを出して exit 0）
:
# 順序違い: 事実の後でアドレスを取る形（従来から正しく落ちる）
:
# 呼び出しが2段の場合も同じ
:
# rw 借用で直接渡す形（従来から正しく落ちる）
:
# int 版: 値の事実が方向の絞り込みに効く形でも、呼び出しで落とす
:
# ループ本体の中の利用者呼び出し: 境界（a.len の原子）がエスケープ
# した変数のものなら安定とみなさず、確認を残す（修正前はゴミ）
:
one_rangeproof_test "def f(p) { *p = [9]; } def main() { a = [1, 2, 3]; q = &a; s = 0; i@a.len: { f(q); s = s + a[i]; } print(s); return 0; }" "main" 1
# step 115 修正: append の長さ事実の転送は、文位置でも式位置でも
# 効く（式位置は効果の適用で事実が落ちて転送が働かなかった）
one_rangeproof_test "def main() { a = [0, 0]; a.append(0); s = 0; i@3: s = s + a[i]; print(s); return 0; }" "main" 0
one_rangeproof_test "def main() { a = [0, 0]; x = a.append(0); s = 0; i@3: s = s + a[i]; print(s); return 0; }" "main" 0
:
# step 115 修正: 要素への append は根の変数の長さを変えない。
# 根の長さを +1 して証明に使うと範囲外読みが素通りする（修正前
# は segfault した）
:

# step 259: 分岐と短絡の通過条件、検査後の再アクセス、while の帰納範囲。
step259_branches='def work(a: [int], k: int) {
    ?0<=k<a.len: <<a[k];
    print(a[k] if 0 <= k < a.len else 0);
    if 0 <= k && k < a.len && a[k] == 7 { print(1); }
    if k < 0 || k >= a.len || a[k] == 7 { print(2); }
}
work([],0); work([7],-1); work([7],0); work([7],1);'
one_rangeproof_test "$step259_branches" spell_f_work 0
:
step259_short='def work(a: [int], k: int) {
    if 0 <= k < a.len && (true || (k = 1) == 1) { print(a[k]); }
    if 0 <= k < a.len && !(false && (k = 1) == 1) { print(a[k]); }
}
work([7],0);'
one_rangeproof_test "$step259_short" spell_f_work 0
:

step259_checked='def work(a: [int], k: int) { print(a[k]); print(a[k]); }
def constant(a: [int]) { print(a[1]); print(a[0], a[-2]); }
work([7],-1); constant([3,4]);'
one_rangeproof_test "$step259_checked" spell_f_work 1
one_rangeproof_test "$step259_checked" spell_f_constant 1
:
:
:

step259_edges='def stop(a: [int], i: int, j: int) {
    while true { if i+j >= a.len { !; } if i+j < 0 { return; } print(a[i+j]); !; }
}
def skip(a: [int], k: int) { for i in 2 { if k < 0 || k >= a.len { ^; } print(a[k]); } }
def early(a: [int], k: int) { if k < 0 || k >= a.len { return; } print(a[k]); }
stop([],0,0); stop([7],0,0); stop([7],9223372036854775807,1);
skip([],0); skip([8],0); early([],0); early([9],0);'
one_rangeproof_test "$step259_edges" spell_f_stop 0
one_rangeproof_test "$step259_edges" spell_f_skip 0
one_rangeproof_test "$step259_edges" spell_f_early 0
:

step259_affine='def work(n: int) {
    a = [7;11]; m = n+1;
    if 0 <= n && n < 10 { print(a[m]); }
}
def count(a: [int]) { i = 0; while i < a.len { print(a[i]); i++; } }
work(9); work(10); work(9223372036854775807); count([]); count([8]);'
one_rangeproof_test "$step259_affine" spell_f_work 0
one_rangeproof_test "$step259_affine" spell_f_count 0
:

:
:
:
:
:
:
:
:
:

# step 264: 逆順の範囲、途中終了するカウンタ、append の個数、正常復帰。
step264_grid='def scan(h: int) {
    if h < 0 { return; }
    a = [7;h]; lo = 0; hi = h;
    for i in h { if a[i] == 7 { !; } lo++; }
    for i in (0..h).rev { if a[i] == 7 { !; } hi--; }
    for i in lo..hi { print(a[i]); }
}
scan(0); scan(1);'
one_rangeproof_test "$step264_grid" spell_f_scan 0
:
:
:

step264_sum='def jumps(n: int, k: int) {
    if k < 1 { return; }
    a = [7;n]; b = [8;n];
    for i in n {
        for j in 1..=k {
            if i+j >= n { !; }
            if j == 2 { ^; }
            print(a[i+j], b[i+j]);
        }
    }
}
jumps(0,1); jumps(1,9223372036854775807); jumps(3,9223372036854775807);'
one_rangeproof_test "$step264_sum" spell_f_jumps 0
:
:

step264_append='def scan(m: int) {
    a: [(int,int)] = [];
    for t in m { a <- (t,0); }
    a.sort();
    i = 0;
    while i < m {
        j = i;
        while j < m && a[j][0] == a[i][0] { print(a[j][0]); j++; }
        i = j;
    }
}
scan(-1); scan(0); scan(1);'
one_rangeproof_test "$step264_append" spell_f_scan 0
:
:
:

step264_same='def work(n: int, x: int, y: int) {
    d = DSU(n); a = [7;n];
    if d.same(x,y) { print(a[x],a[y]); }
    else { print(a[y],a[x]); }
}
work(1,-1,-1); work(1,0,0); work(2,-2,1);'
one_rangeproof_test "$step264_same" spell_f_work 0
:
:
:

step264_counts='def work(n: int, s: str) {
    cnt = 0;
    for ch in s { if ch == "1" { cnt++; } }
    a = [0]*(n+1);
    for i in n { a[i+1] = a[i]; }
    for i in 0..=(n-cnt) { x = a[i+cnt]+a[i]; print(x); }
}'
one_rangeproof_test "$step264_counts work(0,\"\");" spell_f_work 2
:
:
:

# step 260: 同長配列と文内で通過した範囲、退避済みの更新添え字。
step260_equal='def work(n: int, i: int) {
    a = [8;n]; b = [4;n];
    print(min(a[i], b[i]));
    b[i] = abs(a[i] - b[i]);
    print(b[-1]);
}
work(1,0); work(1,-1); work(2,-2);'
one_rangeproof_test "$step260_equal" spell_f_work 1
:
:
:
:
:
:
:

step260_updates='def work(n: int, i: int, j: int) {
    a = [[2;n];n];
    a[i][j]++;
    return a;
}
print(work(1,-1,0)[0]);'
one_rangeproof_test "$step260_updates" spell_f_work 2
:
:
:
:

step260_extreme='def work(n: int, i: int) {
    a = [4;n]; print(chmin(a[i], 2), chmax(a[i], 1), a);
}
work(1,-1);'
one_rangeproof_test "$step260_extreme" spell_f_work 2
:
:
:

# 初回の読みを証明できても、候補が配列を縮める場合は書き戻しを検査する。
step261_extreme='def work() {
    a = [4, 4];
    for i in 2 { chmin(a[i], 2); }
    print(a);
}
work();'
one_rangeproof_test "$step261_extreme" spell_f_work 0
:
step261_extreme_shrink='def work() {
    a = [4, 4];
    i = 0;
    chmin(a[i], (a = []).len);
} work();'
one_rangeproof_test "$step261_extreme_shrink" spell_f_work 1
:

# Deque の公開ファクトリを利用者関数に差し替えた場合は事実を捨てる。
:

# step 261: 長さを保つコピー、範囲の開始位置、内包表記、スライスの合流。
step261_fixed='def work(n: int) {
    m = 3; a = [4; m]; print(a[0]);
    for pass in n {
        b = [10, 20, 30];
        for i in m { print(a[i-2], b[i]); }
        a = b;
    }
}
work(0); work(1); work(2);'
one_rangeproof_test "$step261_fixed" spell_f_work 0
:

step261_start='def work(n: int) {
    a = [5; n]; b = [8; n]; print(a[1]);
    i@2..n: print(a[i], b[i-2]);
}
work(2); work(3);'
one_rangeproof_test "$step261_start" spell_f_work 1
:
:
:

step261_comp='def work(n: int) {
    a = read_ints(n);
    b = [a[i] i@n];
    print([b[i] i@a.len if i % 2 == 0].sum());
    print([a[i] i@n if a[i] > 0].len);
}
work(0); work(1); work(2);'
one_rangeproof_test "$step261_comp" spell_f_work 0
:

step261_slice='def work(n: int) {
    a = [7; n];
    if n > 2 { a = a[:2]; n = 2; }
    for j in n { print(a[j]); }
}
work(-9223372036854775807 - 1); work(0); work(1); work(2); work(3);'
one_rangeproof_test "$step261_slice" spell_f_work 0
:

:
:
:
:
:
:
:
:
:

# step 258: 入力長、符号付き affine 添え字、床剰余、int の min/max。
step258_input='def work(n: int) {
    >>a[n];
    >>>s[n];
    b = read_ints(n);
    for i in n { print(a[i], s[i], b[i]); }
}
work(read_int());'
one_rangeproof_test "$step258_input" spell_f_work 0
:
:
:
step258_readers='def work(n: int) {
    a = read_ints_dec(n); b = read_tokens(n); c = read_ints2(n, 1);
    for i in n { print(a[i], b[i], c[i].len); }
}
work(read_int());'
one_rangeproof_test "$step258_readers" spell_f_work 0
:
:
:
:

step258_affine='def work() {
    a = [10, 20, 30, 40]; n = a.len;
    i@2..n: { print(a[i-1], a[i-2], a[a.len-1-i]); }
    c = [7; 2*n]; i@n: print(c[2*i]);
    i@n: print(a[0-i-1]);
    b = [50]; i@2..b.len: print(b[i-2], b[b.len-1-i]);
    i@2..2: print(a[i-1]);
}
work();'
one_rangeproof_test "$step258_affine" spell_f_work 0
:
step258_direction='def work(n: int) {
    a = [7; n];
    if a.len > 0 { i@2..a.len: print(a[i-1], a[i-2], a[a.len-1-i]); }
}
work(0); work(1); work(2); work(3);'
one_rangeproof_test "$step258_direction" spell_f_work 0
:
:
:
one_rangeproof_test 'def work(n: int) {
    a = [0; n]; i@a.len: print(a[(i + 9223372036854775807) - 9223372036854775807]);
} work(2);' spell_f_work 1

step258_mod='def work(n: int, sm: int) {
    a = [11; n]; i@a.len: print(a[(0-i-1) % a.len]);
    ok = [42; 200]; sm %= 200; print(ok[sm]);
}
work(1, -1); work(0, -200);'
one_rangeproof_test "$step258_mod" spell_f_work 0
:
one_rangeproof_test 'def work(n: int) { a = [1; n]; print(a[-1 % a.len]); } work(1);' spell_f_work 1
:
:
:
:

step258_clamp='counter = 0;
def next(i: int) -> int { counter = 10*counter + i; return i; }
def work(n: int) {
    a = [99; n];
    if a.len > 0 { print(a[min(max(next(1),next(2),0),a.len-1,max(next(3),0))], counter); }
}
work(0); work(1);'
one_rangeproof_test "$step258_clamp" spell_f_work 0
:
:
:
:
:

# step 257: 地点の長さ等式、局所の別名、検査済み添え字の再利用。
step257_equal='def work(n: int) -> int {
    a = [1; n]; b = [2; n]; c = a; p = [3; n + 1]; z = a.len; s = 0;
    for i in a.len { j = i; s += b[i] + c[i] + a[j] + p[i + 1]; }
    for i in z { s += a[i]; }
    for i in z..0 { s += c[i]; }
    return s;
}
print(work(read_int()));'
one_rangeproof_test "$step257_equal" spell_f_work 0
:
:
:
step257_update='def update(n: int, i: int, x: int) -> int {
    a = [2; n]; a[i]++; a[i] += x; return a.sum(0..a.len);
}
print(update(read_int(), read_int(), 3));'
one_rangeproof_test 'def work(n: int) { a = [1; n]; for i in a.len { a[i]++; } print(a); } work(1);' spell_f_work 0
:
one_rangeproof_test "$step257_update" spell_f_update 1
:
:
:
:
:
:
:
:

:
:
:
:
:
one_rangeproof_test 'def delta() -> int { return 1; } def work(i: int) { a = [1, 2]; a[i] += delta(); } work(-1);' spell_f_work 1
:

:
:
:
:
:
one_rangeproof_test 'def work(n: int) { a = [0; n]; for i in 0..n + 1 { print(a[i]); } } work(1);' spell_f_work 1

# 式の副作用が追跡枠を超えた場合も、最後の短縮を見落とさない。
step257_touch='def work() { a = [1, 2];'
for ((step257_i=0; step257_i<32; step257_i++)); do
    step257_touch+=" x${step257_i} = 0;"
done
step257_touch+=' v = 0 + ('
for ((step257_i=0; step257_i<32; step257_i++)); do
    step257_touch+="(x${step257_i} = 1) + "
done
step257_touch+='(a = [3]).len); for i in 2 { print(a[i]); } } work();'
:

:

# 長い等式列は途中で打ち切り、添え字の検査を保持する。
step257_alias='def work(n: int) { a = [1; n]; for i in a.len { j0 = i;'
for ((step257_i=1; step257_i<=17; step257_i++)); do
    step257_alias+=" j${step257_i} = j$((step257_i - 1));"
done
step257_alias+=' print(a[j17]); } } work(1);'
one_rangeproof_test "$step257_alias" spell_f_work 1

# step 118: Dict への複合代入の高速経路。単純な右辺では探査1回の
# __probe_update__ が使われ、右辺に呼び出しや対象 Dict への参照が
# ある形・入れ子の Dict では従来の __setitem__ 経路に落ちることを、
# 生成 asm の呼び出し先で確認する
one_dict_opassign_test() {
    printf '%s' "$1" > dochk.sp
    "$SPELL" -S -o dochk dochk.sp
    if grep -q '__probe_update__' dochk.s; then
        got=1
    else
        got=0
    fi
    if [ "$got" != "$2" ]; then
        echo "dict opassign test failed: probe=$got want=$2: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f dochk.sp dochk.s
}

one_dict_opassign_test "d: Dict<int, int> = Dict(zero_int); d[1]++; d[2] += 3;" 1
one_dict_opassign_test "d: Dict<int, int> = Dict(zero_int); x = 3; d[1] += x * 2;" 1
one_dict_opassign_test "def f(v: int) -> int { return v; } d: Dict<int, int> = Dict(zero_int); d[1] += f(2);" 0
one_dict_opassign_test "d: Dict<int, int> = Dict(zero_int); d[1] += d[2];" 0
one_dict_opassign_test "def zd() -> Dict<int, int> { return Dict(zero_int); } d: Dict<int, Dict<int, int>> = Dict(zd); d[1][2]++;" 0
# 式の位置での Dict 複合代入の値は新しい値（step 118 で言語の他の
# 複合代入に揃えた。従来は __setitem__ の残り値で不定だった）
:

# step 119: その場で作られる新鮮なキー（タプルリテラル等）は、キー
# 実体をヒープに作らずフィールド値のまま探査する（__probe_view__）。
# ヒット時は実体化ゼロ、ミス時は実体化して従来の __getitem__ /
# __probe_update__ に落ちる。キー式が変数など新鮮でない形、キー
# クラスが構造条件（__hash__ はフィールド読みと算術だけ、__eq__ は
# フィールド同士の等号の連言、__init__ は自明）を満たさない形では
# 従来経路のままになることを、生成 asm の呼び出し先で確認する
one_dict_keyproj_test() {
    printf '%s' "$1" > dochk.sp
    "$SPELL" -S -o dochk dochk.sp
    if grep -q '__probe_view__' dochk.s; then
        got=1
    else
        got=0
    fi
    if [ "$got" != "$2" ]; then
        echo "dict key projection test failed: probe_view=$got want=$2: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f dochk.sp dochk.s
}

one_dict_keyproj_test "d: Dict<Pos2, int> = Dict(zero_int); print(d[{1, 2}]);" 1
one_dict_keyproj_test "d: Dict<Pos2, int> = Dict(zero_int); d[{1, 2}]++;" 1
one_dict_keyproj_test "d: Dict<Pos3, int> = Dict(zero_int); print(d[{1, 2, 3}]);" 1
one_dict_keyproj_test "d: Dict<Pos2, int> = Dict(zero_int); k = {1, 2}; print(d[k]);" 0
one_dict_keyproj_test "d: Dict<str, int> = Dict(zero_int); print(d[\"a\"]);" 0
one_dict_keyproj_test "class K { a: int; def __init__(self, a: int) { self.a = a; } def __hash__(self) -> int { return self.a * 3; } def __eq__(self, o: K) -> bool { return self.a == o.a; } } d: Dict<K, int> = Dict(zero_int); print(d[K(5)]);" 1
one_dict_keyproj_test "def h(v: int) -> int { return v; } class K { a: int; def __init__(self, a: int) { self.a = a; } def __hash__(self) -> int { return h(self.a); } def __eq__(self, o: K) -> bool { return self.a == o.a; } } d: Dict<K, int> = Dict(zero_int); print(d[K(5)]);" 0
# step 119: 射影経路でも意味論は従来と同一（集計・衝突・工場の
# 呼び出し回数（値用＋埋め草用）・keys() の順序と格納キー実体）
:
:
:
:
:
:

# step 217: 未到達の関数が参照しても、標準の初期化・領域や
# その初期化専用の解放ヘルパは出さない。利用者の初期化は残す。
    one_reach_test 'g = 42; def unused() -> int { return __char_strs.len + __stdin_buf.len + __frac_max; } def main() { print(g); }' \
        '^spell_g_g:' 'spell_g___\(char_strs\|stdin_\|frac_\)\|__rt_spell_free_array'
    one_reach_test 'def main() { print(f"max={__frac_max}"); }' \
        '^spell_g___frac_max:' 'spell_g___\(char_strs\|stdin_\|frac_min\)\|__rt_spell_free_array'
:
:
:
:

# (a) hello 相当では Dict のメソッドも read_file のヘルパも出ない
one_reach_test "def main() { print(42); return 0; }" "__rt_spell_print_int" "__rt_spell_int_to_str\|println"
one_reach_test "def main() { print(42, end=\"!\"); return 0; }" "__rt_spell_int_to_str" "__rt_spell_print_int"
one_reach_test "def main() { print(\"42\"); return 0; }" "__println" "__rt_spell_read_file_chars" "_uprintln"
# (b) read_file を使うと対応するヘルパが出る。Deque は使わないので出ない
one_reach_test "def main() { d = read_file(\"x\"); print(d.ok); return 0; }" "__rt_spell_read_file_chars" "Deque"
# (c) 呼ばれない自作関数は出ず、呼ばれるものは出る
one_reach_test "def alpha() -> int { return 1; } def omega() -> int { return 2; } def main() { return alpha(); }" "alpha" "omega"
# (d) 関数値を保持して後から呼ぶ・クロージャ・Dict のファクトリ関数名渡し
:
:

one_driver_test "def main() { a = args(); print(a[1]); print(a[2]); return 0; }" "hello\nworld\n" "" 0 hello world
one_driver_test "def main() { ok = write_file(\"drv_data.txt\", \"roundtrip 59\\n\"); d = read_file(\"drv_data.txt\"); print(ok); print(d.ok); print(d.text); return 0; }" "true\ntrue\nroundtrip 59\n\n" "" 0
one_driver_test "def main() { d = read_file(\"drv_missing.txt\"); print(d.ok); print(d.text.len); return 0; }" "false\n0\n" "" 0
one_driver_test "def main() { print(\"out\"); eprint(\"err\"); eprint(42); return 0; }" "out\n" "err\n42\n" 0
one_driver_test "def main() { print(\"before\"); exit(3); print(\"after\"); return 0; }" "before\n" "" 3
# step 138: exit の引数省略は exit(0)。糖衣 `!!` は exit() と等価で、
# 文の終わり（`;`・改行・`}`）が直後に続く場合だけが対象。出力は
# リダイレクト（パイプ相当）でもフラッシュされて届くこと
one_driver_test "def main() { print(\"before\"); exit(); print(\"after\"); return 0; }" "before\n" "" 0
one_driver_test "def main() { print(\"before\"); !!; print(\"after\"); return 0; }" "before\n" "" 0
one_driver_test "def main() { print(\"before\"); if (true) { !! } print(\"after\"); return 0; }" "before\n" "" 0
one_driver_test "print(1); exit(); print(2);" "1\n" "" 0
one_driver_test "print(1); !!; print(2);" "1\n" "" 0
one_driver_test "def deep() { exit(5); } def main() { print(7); i = 0; while (i < 10) { if (i == 3) { deep(); } i = i + 1; } print(9); return 0; }" "7\n" "" 5
one_driver_test "def main() {
    print(1);
    ? true: !!
    print(2);
    return 0;
}" "1\n" "" 0
one_driver_test "def main() {
    print(1);
    !!
    print(2);
    return 0;
}" "1\n" "" 0
# step 104 修正: __spell_prelude_init は冪等。利用者コードから
# 明示的に呼び直しても、構築済みの1文字キャッシュ（256枠）が
# リセットされず、chr / s[i] がそのまま動き続ける
:
# step 65: append の基本（連結と同じ見た目で、長さが伸びる）
:
# step 65: ランタイムヘルパが作る配列（read_file の文字コード列）にも
# cap が書かれていて、append で伸ばせること。100回伸ばして中身を確かめる
one_driver_test "def main() { ok = write_file(\"drv_data.txt\", \"ab\"); d = read_file(\"drv_data.txt\"); t = d.text; i = 0; while (i < 100) { t = t + \"c\"; i = i + 1; } print(t.len); print(t[0]); print(t[101]); return 0; }" "102\na\nc\n" "" 0
# step 65: 読み取り失敗時に返る空配列（ヘルパの失敗経路）への append
one_driver_test "def main() { d = read_file(\"drv_missing.txt\"); t = d.text + chr(65); print(t); print(t.len); return 0; }" "A\n1\n" "" 0
# step 88: 入口（main）が無いプログラムでもリンクできること。空の
# main が合成され、終了コード 0 で終わる
one_driver_test "" "" "" 0
one_driver_test "def foo() { return 1; }" "" "" 0
# step 88: メソッド名 main は入口と混同されないこと（トップレベル文の
# 合成関数は main になる）
one_driver_test "class C { def main(self) -> int { return 5; } } print(42);" "42\n" "" 0
# step 91: オーバーロードされた関数は署名つきラベルになり、呼ばれた
# 側だけが出力される
one_reach_test "def f(x: int) -> int { return 1; } def f(x: str) -> int { return 2; } def main() { return f(1); }" 'spell_f_f$1$int:' 'spell_f_f$1$str:' 'spell_f_f_s1_sint' 'spell_f_f_s1_sstr'
# step 91: ユーザーが定義した getchar は外部シンボルではないので、
# 32 ビットへの切り詰め（movsxd）を受けない
:
# step 66: 矢印で書く BFS と、メソッド形との等価性
:
:
# step 67: `:` ＋インデント形式（suite）。def / if-elif-else / while /
# for / for...else を colon 形式で書いたプログラム
:
# step 67: class の colon 形式（フィールド＋メソッド、ジェネリクス）
:
# step 67: 1行形 suite（def と if、class も）
:
# step 67: 混在（colon の中に {}、{} の中に colon、3段）
:
# step 67: @ 系の colon 形式（i@n:、@:、@n:）
:
# step 67: コメント行・空行を挟んだ suite と、式の継続行
:
# step 67: 同一プログラムの {} 形と : 形で出力が一致すること（2本）
:
:
:
:
# step 67: トップレベルの colon 文と、注釈つき反復対象（colon 形でも
# 注釈として読める。suite の最初の文が代入でも誤認しない）
:
# step 67: for...else の colon 形式（break したら else は動かない）
:
# step 70: 真理値リテラル。4綴りの print、yn、括弧なし条件
:
:
# step 70: 配列の要素・Dict の値としての真理値リテラル
:
# step 72: >>> は文字列トークンの入力（対象 = in_str と同じ）
:
:
:
:
# step 72: 3重にネストしたジェネリクス注釈（>>> が閉じ括弧3つとして読める）
:
:
# step 72: 個数形 >> a[n]（未束縛の基底名は個数形、束縛済みは添字形）
:
:
:
:
:
# step 75: 個数形の n 次元化（未束縛の基底名なら角括弧の並びは全て個数）
:
:
:
# step 75: 小配列は枠ごとに作られる（行同士で共有しない）
:
# step 75: >>> の二次元（文字列）
:
# step 75: 束縛済みの二次元配列への >> a[1][2] は従来どおり1要素読み
:
# step 75: 次元 0（何も読まず、空の方向ができるだけ）
:
# step 75: 個数式はそれぞれ1回だけ評価される（副作用つき関数で数える）
:
# step 75: 個数式は左から順に評価される（返す個数が違う関数で順序を区別する）
:
# step 75: 角括弧の継続は同じ行だけ（次の行の `[` を個数として飲み込まない）
:
# step 72: 対象は空白区切りでも並べられる（カンマとの混在も可）
:
:
:
:
# step 72: 空白区切りの継続は同じ行だけ（次の行の文を飲み込まない）
:
# step 73: 文頭 `?` の if 糖衣（elif / else の連鎖、入力との組み合わせ）
:
# step 76: 引数なし構築。要素型の既定は int で、push / pop / len /
# 反復まで通常の Deque<int> として動く
:
# step 76: Deque() の引数なし構築。容量の倍増（補ったファクトリが呼ばれる
# 経路）でも中身が保たれる
:
# step 201 / 240: 公開操作で円環をまたぎ、添字・スナップショット・倍増を確認する。
:
# 非 2 冪と長さ 1 でも、配列長を除数にした剰余の汎用経路が動く。
:
# step 201: 配列長を除数にしても、左右はこの順に一度だけ評価する。
:
# step 76: 構築時の型引数（Deque<str> / Deque<bool>）
:
# step 76: 期待型が効く引数なし構築（関数の引数位置と注釈）
:
# step 76: ユーザー定義ジェネリッククラスでの型引数明示（注釈なし構築）。
# 入れ子の Deque<Deque<int>> も、ファクトリを渡せば従来どおり構築できる
:
# step 192: 型引数や注釈から配列・タプル・クラスのファクトリを合成する
:
# step 192: 明示ファクトリの呼び出しと戻り値を維持する
:
# step 76: Dict<str, int>(zero_int) を注釈なしで構築できる（型引数の
# 明示は一般機能）。無いキーの読み取りでは初期値が入る（意味論は不変）
:
# step 76: ファクトリ形でも、注釈が無ければ要素型の既定 int が効く
:
# step 77: Pos リテラルの表示（__str__ は空白区切り）と演算
:
# step 77: a[p] の添字は一度だけ評価される（副作用の回数で固定する）
:
# step 77: 型を引数に渡す構築（int / str / Pos2）
:
# step 77: Deque([int]) の要素配列は互いに独立（片方への append が
# 他方へ漏れない）
:
# step 77: ゼロ化できるユーザークラスへの型渡し（__init__ の引数を
# ゼロで埋めた構築がファクトリになる）
:
# step 77: BFS の実例。グリッドを >> / >>> で読み、dirs の Pos リテラル
# 配列と p + d の加算で隣接セルを列挙し、Deque(Pos2) と
# Dict<Pos2, int> で最短路を出す（利用者の想定イディオムを固定する）
:
# step 78: レジスタ名のグローバル変数を関数内から読み書きする
:
# step 78: トップレベルの @ ループ変数がレジスタ名（si）でも壊れない
# （利用者が ABC088 D で踏んだ実例の形）
:
# step 78: 条件の直後の `?` はエラーになるが、コロン形・波括弧形の
# 正当な入れ子の `?` は動き続ける
:
# step 79: while の条件に Deque を直接書く BFS 風ループ（空で止まる）
:
# step 80: `@? q:` でも同じ BFS 風ループが書ける（コロン形・矢印ポップ）
:
# step 79: Deque / str / Dict / 配列の __bool__（空かどうか）
:
# step 79: && の短絡と ! でも __bool__ が効く（空の間は pop_front を呼ばない）
:
# step 81: 利用者のグリッド BFS の形。隣接マスの判定を安全添え字
# （dist?[np] == -1 の値比較と、s?[np] の単独 bool 形）だけで行い、
# 盤外の隣接は範囲チェックが弾く。最短路は 8。壁つきグリッドでの
# s?[np] == "." の値比較つきの形は、s[i] が1文字 str を返すように
# なる後続 step で追加する
:
# step 81: 単独形（bool）と多段の比較、!= で範囲外が偽になること
:
# step 81: [str] への Pos 安全添え字と、str 対象の安全添え字。
# str の要素の値そのもの（int か str か）は固定せず、範囲チェックの
# bool 形と、範囲外で比較が false になる形だけで確認する
:
# step 82: 利用者の書き方そのままの BFS（step 81/84 の持ち越し）。
# dist は [[-1; w]; h] で作り、隣接マスの判定は s?[np] == '.' の
# 値比較つき安全添え字で行う。ゴールは添え字糖衣の成分順
# （a[p] = a[p[0]][p[1]]、第0成分が行）で (h - 1, w - 1)
:
# step 82: while + for の入れ子の中での比較形の安全添え字の数え上げ。
# 開始セルはいずれも盤内（(0, 3) は0行3列）で、有効な隣接は各2つ
:
# step 85: スライスと文字列メソッド第1弾の出力
:
# step 220: 正規化、評価順、コピーの独立性、直接呼び出しを確認する。
slice_case='order = 0;
def source() -> [int] { order = order * 10 + 1; return [11, 22, 33]; }
def lo() -> int { order = order * 10 + 2; return -2; }
def hi() -> int { order = order * 10 + 3; return 100; }
def main() {
    part = source()[lo():hi()];
    print(order, part[0], part[1]);
    a = [11, 22, 33];
    b = a[:];
    b[0] = 7;
    a[1] = 8;
    b.append(44);
    print(a.len, a[0], b.len, b[1], b[3]);
    e: [int] = [];
    x = e[:];
    y = a[3:1];
    print(x.len, y.len, a[100:].len);
    x.append(9);
    y.append(10);
    print(e.len, x[0], y[0]);
    direct = a.__slice__(-1, 1);
    print(direct[0], direct[1]);
    nested = [[4], [5]];
    ns = nested[:1];
    ns[0][0] = 6;
    print(nested[0][0], ns[0][0]);
}'
:
one_nasm_test "$slice_case" memcpy
:
# step 215: 区切り長は実行時に決まり、各要素の内容と空要素の位置も照合する。
split_case='def check(s: str, sep: str, want: [str]) -> bool {
    got = s.split(sep);
    if (got.len != want.len) { return false; }
    for i in got.len { if (got[i] != want[i]) { return false; } }
    return true;
}
def main() {
    print(check(",a,,b,", ",", ["", "a", "", "b", ""]));
    print(check(",", ",", ["", ""]));
    print(check("", ",", [""]));
    print(check("abc", ",", ["abc"]));
    print(check("abc", "", ["abc"]));
    print(check("", "", [""]));
    print(check("aaaaa", "aa", ["", "", "a"]));
    print(check("a::b::", "::", ["a", "b", ""]));
    print(check("a", "::", ["a"]));
    print(check("甲界乙界", "界", ["甲", "乙", ""]));
    nul = str([0]);
    high = str([255]);
    print(check(nul + "a" + nul, nul, ["", "a", ""]));
    print(check(high + "a" + high, high, ["", "a", ""]));
}'
:
one_nasm_test "$split_case"
# step 87: 32ビットに収まらない整数リテラルの値そのもの
:
# step 87: read_int が先行空白（連続・先頭）を読み飛ばす
:
:

# step 126: 漏れの回帰ガード。仮想メモリ上限の下で実行し、漏れる
# 形（上限を超えて落ちる）が直っていることを見る。出力も照合する。
# $1=プログラム $2=期待する標準出力 $3=上限 (KB)
one_leak_test() {
    printf '%s' "$1" > leakchk.sp
    compile_spell leakchk leakchk.sp
    out=$( (ulimit -v "$3"; ./leakchk) 2>/dev/null )
    rc=$?
    if [ $rc -ne 0 ] || [ "$out" != "$2" ]; then
        echo "leak test failed: rc=$rc out=$out: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f leakchk.sp leakchk leakchk.s
}

    one_leak_test 'def exchange_arrays(rw a: [int], rw b: [int]) { a<->b; }
    def main() {
        a = [1; 50000]; b = [2; 50000]; rows = [[3; 50000], [4; 50000]];
        i@300: { a<->b; exchange_arrays(a, b); rows[0]<->rows[1]; rows[0]<->rows[-2]; }
        print(a[0], b[0], rows[0][0], rows[1][0]);
    }' "1 2 3 4" 65536
    one_leak_test 'class Box {
        items: [int];
        def __init__(self, v: int) { self.items = [v; 50000]; }
        def __lt__(self, o: Box) -> bool { return self.items[0] < o.items[0]; }
    }
    def main() {
        i@250: {
            a = Box(1); b = Box(2); a<->b; a<=>b; a.items<->b.items;
            Box(i).items[0]<->b.items[0];
            [i; 50000][0]<->b.items[0];
        }
        print("done");
    }' "done" 65536

# Dict 要素への書き戻し append（126a の漏れ修正＋126b の融合。
# 修正前はピーク約 783 MB で上限に当たる）
one_leak_test "def main() { d = Dict<str, [int]>(() -> [int] => []); i@10000: d[\"k\"].append(i); print(d[\"k\"].len); return 0; }" "10000" 262144
# フィールドの上書きで追い出される旧値（126a）
one_leak_test "class B { f: [int]; def __init__(self) { self.f = []; } } def main() { b = B(); i@500: b.f = [0; 100000]; print(b.f.len); return 0; }" "100000" 262144
# 一時配列からの要素束縛（126a の hoist 切り分け）
one_leak_test "def main() { d = Dict<str, [Pos2]>(() -> [Pos2] => []); i@100000: d[\"k\"].append({i, i}); s = 0; j@500: { p = d[\"k\"][50000]; s = s + p.x; } print(s); return 0; }" "25000000" 262144
# 素の setitem の右辺一時値と追い出される旧値（126a）
one_leak_test "def main() { d = Dict<str, [int]>(() -> [int] => []); d[\"k\"] = [0; 50000]; i@500: d[\"k\"] = d[\"k\"]; print(d[\"k\"].len); return 0; }" "50000" 262144
# トップレベルのループ変数が所有する要素（プロトコル反復で毎回新しい
# 配列が返る形）もループ終了で解放されること（step 143）
one_leak_test "class ArrGen { n: int; i: int; def __init__(self, n: int) { self.n = n; self.i = 0; } def __has_next__(self) -> bool { return self.i < self.n; } def __next__(self) -> [int] { self.i = self.i + 1; return [0; 2000]; } } class ArrColl { def __iter__(self) -> ArrGen { return ArrGen(3); } } c = ArrColl(); s = 0; k@20000: row@c: s = s + row[0]; print(s);" "0" 262144

# step 281: 一時配列・ro 配列・zip を回す for が反復の複製を解放すること
one_leak_test "class G { a: [int]; def __init__(self) { self.a = [1; 1000]; } def get(self) -> [int] { return self.a; } } def main() { g = G(); s = 0; k@100000: { for x in g.get { s += x; break; } } print(s); return 0; }" "100000" 65536
one_leak_test "def f(ro a: [str], ro b: [int]) -> int { s = 0; for x in a { s += x.len; } for y in b { s += y; } for x, y in zip(a, b) { s += y; } return s; } def main() { a = [\"ab\"; 2000]; b = [1; 2000]; s = 0; k@3000: { s += f(a, b); } k@2000000: { for di, dj in [(0, 1), (1, 0)] { s += di + dj; } } print(s); return 0; }" "28000000" 65536

# step 157 修正 (Luna レビュー P2): 配列内タプルのコピー・解放と、
# 比較書き換えの退避一時値の解放。どちらも反復で漏れると上限に当たる
one_leak_test "def main() { s = 0; i@2000: { a = [(i, i + 1); 5000]; s = s + a[4999][1] - a[4999][0]; } print(s); return 0; }" "2000" 262144
one_leak_test "def f(i: int) -> ([int], int) { return ([i; 1000], i); } def main() { s = 0; i@30000: { if (f(i) == f(i)) { s = s + 1; } } print(s); return 0; }" "30000" 262144
# step 158: フィールド配列の要素へ呼び出し結果を格納する形
# （LazySegTree の apply_node）で、追い出される旧値が解放される
# こと。修正前は右辺に呼び出しがあると上書きドロップが付かず、
# 反復ごとに旧タプル（中の配列ごと）が漏れて上限に当たった
one_leak_test "def make(i: int) -> ([int], int) { return ([i; 1000], i); } class Seg { d: [([int], int)]; def __init__(self) { self.d = [([0], 0); 4]; } def step(self, i: int) { self.d[0] = make(i); } } def main() { seg = Seg(); i@50000: seg.step(i); print(seg.d[0][1]); return 0; }" "49999" 262144

# step 126b: Dict append 融合の回帰ガード。融合 ON の生成 asm に
# __probe_update__ が現れること（$3=1 のとき。ゲートで従来形に
# 落ちる形は $3=0）、OFF（環境変数）では現れないこと、ON/OFF で
# 出力が一致し期待どおりであることを見る
one_fusion_test() {
    printf '%s' "$1" > fusechk.sp
    "$SPELL" -S -o fusechk fusechk.sp
    cc -o fusechk fusechk.s funcs.o
    out_on=$(./fusechk)
    if grep -q "__probe_update__" fusechk.s; then got=1; else got=0; fi
    if [ "$got" != "$3" ]; then
        echo "fusion test failed: probe presence=$got want=$3 (on): $1"
        fail_count=$((fail_count+1))
    fi
    SPELL_DISABLE_DICT_APPEND_FUSION=1 SPELL_DISABLE_DICT_READ_FUSION=1 "$SPELL" -S -o fusechk fusechk.sp
    cc -o fusechk fusechk.s funcs.o
    out_off=$(./fusechk)
    if grep -q "__probe_update__" fusechk.s; then
        echo "fusion test failed: __probe_update__ present with fusion disabled: $1"
        fail_count=$((fail_count+1))
    fi
    if [ "$out_on" != "$2" ] || [ "$out_off" != "$2" ]; then
        echo "fusion test failed: on=$out_on off=$out_off want=$2: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f fusechk.sp fusechk fusechk.s
}

# 融合が効く形: ミス＋工場つきの基本形
one_fusion_test "def main() { d = Dict<str, [int]>(() -> [int] => [7]); d[\"a\"].append(1); d[\"b\"].append(2); d[\"a\"].append(3); print(d[\"a\"].len); print(d[\"a\"][2]); print(d[\"b\"].len); return 0; }" "3
3
2" 1
# ゲートで従来形に落ちる形: 引数の中の呼び出しが同じキーへ書く。
# 従来形は [0, 2]（スナップショット→公開）で、融合すると
# [1, 2] になってしまう。読みは変数経由にして、probe の有無が
# append 融合だけを反映するようにしてある（step 127 の read
# 融合も __probe_update__ を使うため）
one_fusion_test "g = Dict<str, [int]>(() -> [int] => []); def f() -> int { g[\"k\"] = [1]; return 2; } def main() { g[\"k\"] = [0]; g[\"k\"].append(f()); x = g[\"k\"]; print(x.len); print(x[0]); print(x[1]); return 0; }" "2
0
2" 0
# step 127: Dict getitem の read-through（.len 読みと単一要素読み
# の融合）の回帰ガード。append 融合は両環境で止めて、生成 asm の
# __probe_update__ が read 融合だけを反映するようにする。$3=1 で
# 融合が効くこと、$3=x で有無を見ないこと、OFF
# （SPELL_DISABLE_DICT_READ_FUSION）では現れないこと、ON/OFF で
# 出力が一致し期待どおりであることを見る
one_read_fusion_test() {
    printf '%s' "$1" > rfusechk.sp
    SPELL_DISABLE_DICT_APPEND_FUSION=1 "$SPELL" -S -o rfusechk rfusechk.sp
    cc -o rfusechk rfusechk.s funcs.o
    out_on=$(./rfusechk)
    if grep -q "__probe_update__" rfusechk.s; then got=1; else got=0; fi
    if [ "$3" != "x" ] && [ "$got" != "$3" ]; then
        echo "read fusion test failed: probe presence=$got want=$3 (on): $1"
        fail_count=$((fail_count+1))
    fi
    SPELL_DISABLE_DICT_APPEND_FUSION=1 SPELL_DISABLE_DICT_READ_FUSION=1 "$SPELL" -S -o rfusechk rfusechk.sp
    cc -o rfusechk rfusechk.s funcs.o
    out_off=$(./rfusechk)
    if grep -q "__probe_update__" rfusechk.s; then
        echo "read fusion test failed: __probe_update__ present with read fusion disabled: $1"
        fail_count=$((fail_count+1))
    fi
    if [ "$out_on" != "$2" ] || [ "$out_off" != "$2" ]; then
        echo "read fusion test failed: on=$out_on off=$out_off want=$2: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f rfusechk.sp rfusechk rfusechk.s
}

# 融合が効く基本形: .len 読みと要素読み（ミス＋工場を含む）
one_read_fusion_test "def main() { d = Dict<str, [int]>(() -> [int] => [7]); print(d[\"a\"].len); print(d[\"a\"][0]); d[\"a\"] = [10, 20, 30]; print(d[\"a\"].len); print(d[\"a\"][0]); print(d[\"a\"][2]); print(d[\"a\"].len()); return 0; }" "1
7
3
10
30
3" 1
# ミス時の工場と挿入は融合でも従来と同じだけ観測できる（工場の
# 回数は insert_entry の埋め草呼び出し込みで従来と一致する。
# この並びでは値の生成＋埋め草で2回）
one_read_fusion_test "cnt = [0]; def mk() -> [int] { cnt[0] = cnt[0] + 1; return [42]; } def main() { d = Dict<str, [int]>(mk); print(d[\"x\"].len); print(d[\"x\"][0]); print(d[\"x\"].len); print(cnt[0]); print(d.len); return 0; }" "1
42
1
2
1" 1
# クラス要素の読み（格納実体とコピーで同じ参照が返る）
one_read_fusion_test "def main() { d = Dict<str, [Pos2]>(() -> [Pos2] => []); d[\"k\"] = [{1, 2}, {3, 4}]; p = d[\"k\"][1]; print(p.x); print(p.y); print(d[\"k\"][0].x); return 0; }" "3
4
1" 1
# ループ内での繰り返し読み（BFS の tp[t][i] の形）
one_read_fusion_test "def main() { d = Dict<str, [int]>(() -> [int] => []); d[\"k\"] = [5, 6, 7, 8]; s = 0; i@d[\"k\"].len: s += d[\"k\"][i]; print(s); print(d[\"k\"].len); return 0; }" "26
4" 1
# 干渉する添え字は従来形へ落ちる: 添え字の中の呼び出しが同じ
# キーを付け替える。従来形はスナップショット [1, 2, 3] から
# 読むため 1、ゲートなしで融合すると付け替え後の [9, 9, 9]
# から読んで 9 になる
one_read_fusion_test "g = Dict<str, [int]>(() -> [int] => []); def f() -> int { g[\"k\"] = [9, 9, 9]; return 0; } def main() { g[\"k\"] = [1, 2, 3]; print(g[\"k\"][f()]); print(g[\"k\"][0]); return 0; }" "1
9" x
# 要素型が配列なら従来形へ落ちる（格納実体への別名になるため）
one_read_fusion_test "def main() { d = Dict<str, [[int]]>(() -> [[int]] => []); d[\"k\"] = [[1, 2], [3]]; x = d[\"k\"][0]; print(x.len); print(x[1]); print(d[\"k\"].len); return 0; }" "2
2
2" x
# 格納対象は融合しない: 入れ子の要素格納は従来どおり一時コピー
# への格納（結果は失われる）で、読みだけが融合する
one_read_fusion_test "def main() { d = Dict<str, [int]>(() -> [int] => [5, 6]); d[\"k\"][0] = 99; print(d[\"k\"][0]); print(d[\"k\"][1]); return 0; }" "5
6" x
# 融合経路でも範囲チェックが効く
:

# step 135: 内包表記の集約融合（sum / len / min / max）。融合 ON
# では prelude の集約メソッド呼び出しが生成コードから消え、OFF
# （SPELL_DISABLE_COMP_FUSION=1）では残ること、出力が両者と
# 期待値で一致することを確認する。第3引数がメソッド名のときは
# class$array$int.<name> の呼び出し有無も見る（"x" で省略）
one_comp_fusion_test() {
    printf '%s' "$1" > cfusechk.sp
    "$SPELL" -S -o cfusechk cfusechk.sp
    cc -o cfusechk cfusechk.s funcs.o
    out_on=$(./cfusechk)
    if [ "$3" != "x" ] && grep -q "call class\\\$array\\\$int.$3" cfusechk.s; then
        echo "comp fusion test failed: class\$array\$int.$3 called with fusion on: $1"
        fail_count=$((fail_count+1))
    fi
    SPELL_DISABLE_COMP_FUSION=1 "$SPELL" -S -o cfusechk cfusechk.sp
    cc -o cfusechk cfusechk.s funcs.o
    out_off=$(./cfusechk)
    if [ "$3" != "x" ] && ! grep -q "call class\\\$array\\\$int.$3" cfusechk.s; then
        echo "comp fusion test failed: class\$array\$int.$3 not called with fusion off: $1"
        fail_count=$((fail_count+1))
    fi
    if [ "$out_on" != "$2" ] || [ "$out_off" != "$2" ]; then
        echo "comp fusion test failed: on=$out_on off=$out_off want=$2: $1"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f cfusechk.sp cfusechk cfusechk.s
}

# 融合が効く基本形: int 要素の sum / min / max と len（両綴り）
one_comp_fusion_test "def main() { a = [5, 3, 8, 1]; print([x * 2 x@a].sum()); return 0; }" "34" sum
one_comp_fusion_test "def main() { a = [5, 3, 8, 1]; print([x x@a].min()); print([x x@a].max()); return 0; }" "1
8" min
one_comp_fusion_test "def main() { a = [5, 3, 8, 1]; print([x x@a].max()); return 0; }" "8" max
one_comp_fusion_test "def main() { a = [5, 3, 8, 1]; print([x x@a].len); print([x x@a].len()); print([x x@a if x > 4].len); return 0; }" "4
4
2" x
# 範囲・str・Dict ソース
one_comp_fusion_test "def main() { print([x * x x@1..5].sum()); return 0; }" "30" sum
one_comp_fusion_test "def main() { s = \"hello\"; print([c c@s].len); return 0; }" "5" x
one_comp_fusion_test "def main() { d = Dict<str, int>(zero_int); d[\"a\"] = 1; d[\"b\"] = 2; print([d[k] k@d].sum()); print([k k@d].len); return 0; }" "3
2" sum
# 要素式の副作用は全形で要素ごとに1回ずつ（min/max の退避確認）
one_comp_fusion_test "cnt = [0]; def bump(x: int) -> int { cnt[0] = cnt[0] + 1; return x; } def main() { a = [3, 1, 4]; print([bump(x) x@a].min()); print(cnt[0]); cnt[0] = 0; print([bump(x) x@a].sum()); print(cnt[0]); return 0; }" "1
3
8
3" min
# 入れ子内包（内側も外側も融合する）
one_comp_fusion_test "def main() { a = [[1, 2], [3, 4]]; print([[y y@x].sum() x@a].sum()); print([[y y@x].len x@a].sum()); return 0; }" "10
4" sum
# クラス要素は融合しない（__add__ の従来経路）。出力だけが一致する
one_comp_fusion_test "class V { v: int; def __init__(self, v: int) { self.v = v; } def __add__(self, o: V) -> V { return V(self.v + o.v); } } def main() { a = [V(1), V(2)]; print([x x@a].sum().v); print([x x@a].len); return 0; }" "3
2" x
# 空の内包: len は 0、min / max は実体化版と同じ範囲外エラー
one_comp_fusion_test "def main() { a: [int] = []; print([x x@a].len); return 0; }" "0" x
:
:
# 空の sum は 0（step 139。融合形・実体化形の両方）。キルスイッチで
# 止めた場合は従来挙動（範囲外エラー）に完全に戻るため、ON/OFF の
# 一致を前提とする one_comp_fusion_test ではなく io テストで固定する
:
:
:
:
:

# step 93: f-string の出力（埋め込み・複数箇所・波括弧エスケープ・
# 入れ子の文字列と f-string・スライス・配列と bool の文字列化）
:


# step 226: 入れ子、単一引用符、既存エスケープとの組み合わせ
:

# step 162: 小型スカラタプルのインライン化。配列要素・ローカル・
# 一時領域はワード列で持ち、関数境界・フィールド・グローバル・
# 捕捉・入れ子では箱詰めへ落とす。既存の未初期化スロットは (0, 0)。
:
:
:
:
:
# step 162 Luna レビュー P2 の回帰固定: グローバル初期化・再代入と
# min/max 引数の箱が漏れないこと（実測ではどちらも漏れていなかった。
# 分解代入の右辺に置いた min/max 形だけは実際に漏れていたため
# 修正済みで、その形も含める）。漏れると上限に当たる反復数にする
one_leak_test "g: (int, int) = (1, 2); i@10000000: g = (i, i + 1); print(g[0]);" "9999999" 262144
one_leak_test "def f(i: int) -> (int, int) { return (i, i + 1); } def main() { s = 0; i@5000000: { x = min(f(i), f(i + 1)); s = s + x[0]; } print(s); return 0; }" "12499997500000" 262144
one_leak_test "def f(i: int) -> (int, int) { return (i, i + 1); } s = 0; i@5000000: { x, y = min(f(i), f(i + 1)); s = s + x + y; } print(s);" "25000000000000" 262144
:
# 複数代入の対象が未初期化のグローバルタプルでも落ちないこと
# （旧値退避が NULL 箱から成分コピーして segfault していた）
:
:

# step 164: キャッシュ付き区間和 a.sum(l..r)。半開区間で、範囲の
# 正規化はスライスと同じ規約（負数は末尾から、[0, 長さ] へ丸め、
# 逆転・空は 0）。終端を含む ..= と Range 値の形も使える。
# 引数なし sum() は従来どおり
:
# 変更経路ごとの再構築: 要素代入・複合代入・++・append・sort・
# ループ変数の書き戻し・コピーの独立性・分解代入・連結
:
# 借用（rw の書き換え・成長、ro での区間和）・入れ子・フィールド・
# Dict 要素
:
# 要素アドレスの逃避（ポインタ・rw 要素引数）と型不明の引数への
# 逃避では、キャッシュを禁止して直接計算に倒すため古くならない
:
# 入力で要素を書き換えても再構築されること（Luna レビュー P2 の
# 実測固定）。入力対象は要素代入へ展開されるため、単独・複数対象・
# 入れ子添字・型不明経由のいずれも要素ストアの無効化を通る。
# 個数形は新しい配列を作るのでキャッシュは最初から無い
:
# 再帰クラス（子・親ポインタで循環する形）を型不明へ渡しても、
# 子孫の [int] のキャッシュが古くならないこと（Luna レビュー P2 の
# 実測固定）。番兵化記述子は再帰クラスで打ち切られるが、型不明の
# ままではフィールド・メソッド・反復・append 等が使えず、子孫の
# 配列へ届く変更は型付きへ戻した先の要素ストアだけであり、そちらは
# 無効化を通る
:
# キャッシュ構築・無効化・配列解放の反復で漏れないこと
one_leak_test "def main() { s = 0; i@2000: { a = [i; 5000]; s = s + a.sum(0..5000); a[0] = 1; s = s + a.sum(0..5000); } print(s); return 0; }" "19988003000" 262144
# 区間和・番兵化・文字列リテラルを含む生成形の NASM 変換ガード
one_nasm_test "def unknown_mut(x) { x[0] = 99; } def main() { a = [1, 2, 3]; s = \"hi\"; print(a.sum(0..3)); unknown_mut(a); print(a.sum(0..3)); print(s); return 0; }"
# step 169: シフト（量チェック・負シフトのエラースタブを含む形）と
# ビット演算・プレースホルダラムダも NASM 変換で壊れないこと
one_nasm_test "def apply(g: fn(int) -> int, x: int) -> int { return g(x); } def main() { n = 3; print(apply(_ << n, 5) + (12 & 10) + ~0); return 0; }"

# step 167: 整数リテラルの指数・桁区切り。範囲記法や e6 という
# 変数名と衝突しないこと、0 の指数は大きくても 0 のままであること
:

# step 168: プレースホルダラムダ。引数位置・注釈つき束縛・return・
# リテラル要素で期待型から引数型が決まること、捕捉、SegTree /
# LazySegTree への直接渡し、既存の `_`（単独代入の変数・分解の
# 破棄・入力の破棄先・ループ変数）を壊さないこと
:
:
:
:

# step 169: ビット演算子。優先順位は Python 準拠、複合代入、
# シフト量64以上の丸め、文頭糖衣（<< 出力・>> 入力・|: else・
# ^ continue・& アドレス）との干渉がないこと
:
:
:
:
:

# step 196: DFS、値コピーと環境の独立性、自己参照の推移的捕捉、void 再帰
:
:
:
:

# step 170: トップレベル再帰クロージャ（グローバル経由）は維持。
# グローバルは呼び出し時点で読まれ、ローカル捕捉は作成時点の
# コピー。前のクロージャへの再代入（ローカル）も有効
:
# step 170: 括弧なしメソッドは呼び出し。a.len の値読み、値返し
# メソッドの括弧なし、変更系の文としての呼び出し、読み取り専用
# メソッドのラムダ包み（対象は捕捉時点のコピーで固定）
:
# step 170: 全経路 return（for-else・while true・if/else）と
# void 関数の末尾式文（捨てる）
:

# step 171: `=>` 式ラムダ（0/1/複数引数、型注釈、ro 借用、戻り型注釈、
# void 呼び出し本体、同名変数の覆い隠し、右結合の入れ子、括弧つき代入式）
:
# step 171: void 本体の `=>` 式ラムダ（print・ユーザ void 関数・`-> void`）
:
# step 171: 期待型のある文脈（引数・注釈束縛・return・配列/タプル要素）
# とジェネリック引数（SegTree / LazySegTree / Dict・明示注釈つき inf/mint99）
:
# step 171: スイート本体 `=>:`（代入右辺・注釈束縛・return・<-・入れ子末尾・
# void スイート・1行形・if/else 入れ子・トップレベルのローカル変数）
:
# step 171: 数値文脈だけの int 既定（プレースホルダ・`=>` 式・`=>:` スイート・
# ビット演算・連鎖比較・論理演算・部分注釈・入れ子）
:
# step 171: `=>`・`=>:`・`$a`・void 式ラムダ・int 既定の NASM 変換ガード
one_nasm_test $'f = (x: int, y: int) -> int =>:\n    s = x + y\n    return s * 2\ng = ($a: [int]) => a.sum()\nh = () -> void => print(7)\nm = _ * 2\n<< f(3, 4) g([1, 2, 3]) m(21)\nh()\n'
# step 171 レビュー指摘の回帰テスト（P1・P2-2・P2-3・P2-4・P3-5(b)・P3-6 単項+・入れ子ラムダ）
:

# step 216: ro 配列の sorted と文字列要素の独立性（空・単要素・重複）。
:
one_nasm_test 'def main() { a = ["cd", "ab"]; b = a.sorted(); b[0][0] = "X"; print(a, b); }'

# step 219: 論理長、64ビット比較、検索値の一度だけの評価、利用者定義の等値。
step219_source=$'calls = 0\ndef needle() -> int:\n    calls += 1\n    return -7\ndef count_sevens(ro a: [int]) -> int:\n    return a.count(needle())\nclass Key:\n    def __eq__(self, other: Key) -> bool:\n        calls += 1\n        return true\ndef main():\n    a: [int] = []\n    << count_sevens(a) calls\n    a.append(-7)\n    << count_sevens(a) calls\n    a.append(4294967289)\n    a.append(-7)\n    << count_sevens(a) a.count(0) calls\n    << [Key(), Key(), Key()].count(Key()) calls\n'
:
one_nasm_test "$step219_source"

# step 172: sort_by / sorted_by（安定性・要素ごと1回評価・各キー型・プレースホルダ/=>/名前付き/オーバーロード）
:
# step 172: sort_with / sorted_with（安定性・C++式比較・Dict書き戻し・区間和キャッシュ無効化）
:
# step 172: first_true / last_true（半開・閉区間・番兵・空範囲・負数・巨大範囲・INT64境界・Range変数・名前付き関数）
:
# step 172: min_by / max_by（同点時は先頭優先・単一要素・各キー型・名前付き関数）と空配列の実行時エラー
:
:
:
# step 172: any / all / count_if / find_if（短絡評価・-1番兵・空配列・プレースホルダ/=>/名前付き）
:
# step 172: map / filter（戻り要素型推論・連鎖・期待型[[str]]・[char]・ジェネリッククラス・SegTree合成・スイート変数・状態付きクロージャ・ro引数）
:
# step 172: リークガード（反復してもメモリが平坦であること: [int]・(int, int)・[[int]]・[(int, [int])]）
one_leak_test $'def main() -> int:\n    s = 0\n    for i in 0..2000:\n        a = [j % 17 for j in 0..200]\n        b = a.sorted_by(x => (x, -x))\n        c = a.sorted_with(_1 > _2)\n        d = a.filter(_ < 10).map(x => (x, x + 1))\n        a.sort_by(-_)\n        s += b[0] + c[0] + d[0][0] + a[0]\n    << s\n    return 0\n' "64000" 262144
one_leak_test $'def main() -> int:\n    s = 0\n    for i in 0..4000:\n        a = [[k for k in 0..100] for j in 0..100]\n        a.sort_by(-_.len)\n        a.sort_with(_1.len < _2.len)\n        s += a[0][1]\n    << s\n    return 0\n' "4000" 262144
one_leak_test $'def main() -> int:\n    s = 0\n    for i in 0..4000:\n        a = [(j, [k for k in 0..100]) for j in 0..100]\n        a.sort_by(-_[0])\n        a.sort_with(_1[0] < _2[0])\n        s += a[0][0] + a[99][1][2]\n    << s\n    return 0\n' "8000" 262144
# step 172 レビュー指摘の回帰 I/O テスト（P2-1 値独立性・P2-2 前方参照・P2-4 空配列・P3-5 前方参照 __lt__・P3-6 map 期待型伝播）
:
# step 172: NASM 変換ガード
one_nasm_test $'a = [3, 1, 4, 1, 5]\nb = a.sorted_by(-_)\nc = a.sorted_with(_1 > _2)\na.sort_by(-_)\n<< b[0] c[0] a[0] a.min_by(-_) a.max_by(-_)\n<< a.any(_ > 4) a.all(_ > 0) a.count_if(_ == 1) a.find_if(_ == 4)\n<< a.filter(_ > 2).map(_ * 2)\n<< first_true(0..10, _ * _ >= 50) last_true(0..=10, _ * _ <= 50)\n'

# step 173: タプル非ヒープ化 step 2（関数境界のインライン受け渡し）
# 6引数インラインタプル＋4成分戻り・引数再代入の独立性・5引数メソッド（2/3/4成分、int/inf/bool）・
# 0引数メソッド括弧なし・終了時ドロップ付き3成分戻り（奇数ワード整列）・所有インスタンス解放前のフィールド戻り
:
# step 173: クロージャ捕捉・SegTree・Heap/Deque 矢印演算子・0引数 pop/peek・memo def・&param・未注釈再帰・非インラインタプル
:
# step 173: リークガード（Heap push/pop・3成分ドロップ戻り・グローバル再代入・min 分解・クロージャ）
one_leak_test $'def mk(x: int) -> (int, int) { return (x, x + 1); }\ndef ret3_drops(x: int) -> (int, int, int) { a = [1, 2, 3]; return (x, x + 1, a.len); }\ng: (int, int) = (0, 0);\ndef main() {\n    pq = Heap<(int, int)>();\n    f: fn((int, int), (int, int)) -> (int, int) = (x, y) => (x[0] + y[0], x[1] + y[1]);\n    s = 0;\n    for i in 0..50000 {\n        pq.push((i, i + 1));\n        d, v = pq.pop();\n        r = ret3_drops(d);\n        a, b = min(mk(i), mk(i + 1));\n        g = mk(i);\n        q = f((d, v), (1, 2));\n        s = s + v + r[2] + a + b + g[0] + q[0] + q[1];\n    }\n    print(s);\n    return 0;\n}\n' "7500300000" 65536
# step 173: タプル確保カウンタ回帰ガード（Heap push/pop・通常関数・ラムダ。step 242 で全カテゴリの確保ゼロを確認）
    cat <<'SPEOF' > tcnt173.sp
def add_p(a: (int, int), b: (int, int)) -> (int, int) { return (a[0] + b[0], a[1] + b[1]); }
def main() {
    pq = Heap<(int, int)>();
    f: fn((int, int), (int, int)) -> (int, int) = (x, y) => (x[0] + y[0], x[1] + y[1]);
    s = 0;
    for i in 0..200 {
        pq.push((i, i + 1));
        d, v = pq.pop();
        r = f(add_p((d, v), (1, 2)), (3, 4));
        s = s + r[0] + r[1];
    }
    print(s);
    return 0;
}
SPEOF
    SPELL_COUNT_TUPLE_ALLOCS=1 "$SPELL" -S -o tcnt173 tcnt173.sp && cc -o tcnt173 tcnt173.s funcs.o
    out=$(./tcnt173 2> tcnt173.err)
    if [ "$out" != "42000" ] || [ "$(grep -cE '^spell tuple allocs: [a-z_]+=0$' tcnt173.err)" -ne 11 ]; then
        echo "tuple alloc count test failed: out=$out"
        cat tcnt173.err
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f tcnt173.sp tcnt173.s tcnt173 tcnt173.err
# step 242: 左辺の値を右辺の副作用より先に退避し、同距離では第2成分で比較する。
:

# step 173: NASM 変換ガード（インラインタプル関数境界・Heap・SegTree・ドロップ付き3成分戻り）
one_nasm_test $'def f3(a: (int, int), b: (int, int, int)) -> (int, int, int) {\n    t = [1, 2];\n    return (a[0] + b[0], a[1] + b[1], b[2] + t.len);\n}\ndef main() {\n    pq = Heap<(int, int)>();\n    pq.push((2, 1));\n    d, v = pq.pop();\n    seg = SegTree([(d, v), (3, 4)], (0, 0), (x, y) => (x[0] + y[0], x[1] + y[1]));\n    r = f3(seg.all_prod, (1, 2, 3));\n    print(r);\n    return 0;\n}\n'
# step 173 レビュー指摘回帰 I/O（P1d 前方参照関数値返し・ラムダ経由・0引数メソッド・注釈付き再帰関数参照・箱入りタプル非誤検知）
:
# step 173 レビュー指摘 P2 回帰リークガード（未注釈再帰ローカル・上書き・一時式・相互再帰中継・未注釈前方参照中継 f->g->h）
one_leak_test $'def rec_local(n: int) {\n    if (n > 0) {\n        x = rec_local(n - 1);\n        return x;\n    }\n    return (7, 8);\n}\ndef rec_temp(n: int) {\n    if (n > 0) {\n        return (rec_temp(n - 1)[0] + 1, 8);\n    }\n    return (7, 8);\n}\ndef mut_a(n: int) {\n    if (n > 0) {\n        x = mut_b(n - 1);\n        return x;\n    }\n    return (7, 8);\n}\ndef mut_b(n: int) {\n    y = mut_a(n);\n    return y;\n}\ndef main() {\n    s = 0;\n    for i in 0..100000 {\n        r1 = rec_local(8);\n        r2 = rec_temp(4);\n        r3 = mut_a(6);\n        s = s + r1[0] + r1[1] + r2[0] + r3[0];\n    }\n    print(s);\n    return 0;\n}\n' "3300000" 65536
one_leak_test $'def f(x: int) -> (int, int) { return g(x); }\ndef g(x: int) { return h(x); }\ndef h(x: int) { return (x, x + 1); }\ndef main() {\n    s = 0;\n    for i in 0..1000000 {\n        r = f(i);\n        s = s + r[0];\n    }\n    print(s);\n    return 0;\n}\n' "499999500000" 65536

# step 175: ArrayIter のスナップショット、書き戻し、解放
:
:
    one_leak_test "def main() { a = [7; 100000]; s = 0; for i in 2000 { it = a.__iter__(); s += it.__next__(); it.__set_current__(9); } print(s); return 0; }" "14000" 65536
# step 177: 桁境界、最小・最大 int、並び順、バイト列、結果の独立性
:
:
# step 177: 共有リテラルとゼロ表記の実行時の内容、および副作用付き補間の連結時点
:
one_nasm_test $'def main() {\n    i = 42;\n    print(f"{i} {-i}");\n    return 0;\n}\n'
# step 178: 先行引数の値の保存、引数再代入の独立性、終了時ドロップ付き戻り
:

# ラッパーの入口コピー1回と、呼び出し後の戻りレジスタ直返しを確認する
    cat <<'SPEOF' > forward178.sp
def add(p: (int, int)) -> (int, int) { return (p[0] + 1, p[1] + 2); }
def relay(p: (int, int)) -> (int, int) { return add(p); }
def main() { print(relay((1, 2))); }
SPEOF
    if ! "$SPELL" -S -o forward178 forward178.sp || ! awk '
        /^spell_f_relay:$/ { relay = 1 }
        relay && /mov .*\[rsi \+ [08]\]/ { copied++ }
        relay && /lea rcx, \[rbp-/ { extra_copy = 1 }
        relay && /call spell_f_add$/ { called = 1; next }
        called && /mov.*\[rbp-/ { spilled = 1 }
        relay && /^ +ret$/ { found = called; exit }
        END { exit !(found && copied == 2 && !extra_copy && !spilled) }
    ' forward178.s; then
        echo "step 178: tuple forwarding assembly test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f forward178.sp forward178.s
# step 180: 条件の比較と短絡は左から一度ずつ評価する。値としての比較も確認する
:

# step 180: 同じ比較でも条件では cmp/jcc、値では setcc を生成する
    cat > branchchk.sp <<'SPEOF'
def branch_step180(x: int) -> int {
    if (x < 180) { return 7; }
    return 9;
}
def value_step180(x: int) -> bool { return x < 180; }
def main() { print(branch_step180(179), value_step180(179)); return 0; }
SPEOF
    if ! "$SPELL" -S -o branchchk branchchk.sp || ! awk '
        /^spell_f_branch_step180:$/ { fn = "branch" }
        /^spell_f_value_step180:$/ { fn = "value" }
        /^[.]global / { fn = "" }
        fn == "branch" && prev ~ /cmp rax, 180$/ && $1 == "jge" { branch = 1 }
        fn == "value" && prev ~ /cmp rax, 180$/ && $1 == "setl" { value = 1 }
        { prev = $0 }
        END { exit !(branch && value) }
    ' branchchk.s; then
        echo "step 180 branch code generation test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f branchchk.sp branchchk.s

# step 182: 切り下げ、広いマスク、除数 1 でも左辺を一度ずつ評価することを確認
pow2_divmod_src=$(cat <<'SPEOF'
calls = 0;
def mark(x: int) -> int { calls += 1; return x; }
def pow2_edges(x: int) {
    print(x / 2, x % 2, x / 256, x % 256);
    print(x % 2147483648, x % 4294967296, x % 8589934592);
    print(x / 4611686018427387904, x % 4611686018427387904);
    print(mark(x) / 1, mark(x) % 1, calls);
}
class Custom {
    def __div__(self, n: int) -> int { return n + 10; }
    def __mod__(self, n: int) -> int { return n + 20; }
}
def main() {
    pow2_edges(-257);
    pow2_edges(257);
    low = -9223372036854775807 - 1;
    pow2_edges(low);
    x = 257;
    d = 3;
    c = Custom();
    print(x / -2, x % -2, x / d, x % d, c / 2, c % 2);
}
SPEOF
)
:

    printf '%s\n' "$pow2_divmod_src" > pow2_divmod.sp
    if ! "$SPELL" -S -o pow2_divmod pow2_divmod.sp || ! awk '
        /^spell_f_pow2_edges:$/ { fn = 1; found = 1 }
        /^[.]global / { fn = 0 }
        fn && $1 == "idiv" { slow = 1 }
        END { exit !(found && !slow) }
    ' pow2_divmod.s; then
        echo "step 182 power-of-two divmod code generation test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f pow2_divmod.sp pow2_divmod.s

# step 174: グローバルの同時代入・引数評価順、箱が必要なアドレス取得、推移的捕捉
:
:

# step 174: トップレベルの SegTree 合成とタプル捕捉の確保カウンタ
    cat <<'SPEOF' > tcnt174.sp
def compose(f: (int, int), g: (int, int)) -> (int, int) {
    return (g[0] * f[0], g[0] * f[1] + g[1]);
}
def make_pair(p: (int, int)) -> fn() -> (int, int) {
    return () => p;
}
def local_field(p: (int, int)) -> (int, int) {
    tree = SegTree(1, p, compose);
    return tree.e;
}
seg = SegTree([(2, 1), (3, 4)], (1, 0), compose)
f = (0, 0)
for i in 10 {
    seg.set(0, (i, i + 1));
    f = seg.prod(0, 2);
}
get = make_pair(f)
print(local_field(get()))
SPEOF
    if ! SPELL_COUNT_TUPLE_ALLOCS=1 "$SPELL" -S -o tcnt174 tcnt174.sp ||
            ! cc -o tcnt174 tcnt174.s funcs.o ||
            ! out=$(./tcnt174 2> tcnt174.err) ||
            [ "$out" != "(27, 34)" ] ||
            ! grep -qx 'spell tuple allocs: boxed_store=0' tcnt174.err ||
            ! grep -qx 'spell tuple allocs: capture_copy=0' tcnt174.err; then
        echo "step 174: tuple allocation test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f tcnt174.sp tcnt174.s tcnt174 tcnt174.err

# step 184: 負添え字、要素格納後の区間和、バイト読み出し、インラインタプル
:

# 一般式の添え字では配列式から先に一度ずつ評価する
:

    cat <<'SPEOF' > index184.sp
def read_step184(ro a: [int], i: int) -> int { return a[i]; }
def main() { print(read_step184([10, 20], -1)); return 0; }
SPEOF
    if ! "$SPELL" -S -o index184 index184.sp || ! awk '
        /^spell_f_read_step184:$/ { fn = 1 }
        /^[.]global / { fn = 0 }
        fn && /mov rdi, (r(bx|1[2-5])|\[rbp-[0-9]+\])$/ { direct = 1 }
        fn && /mov rdi, rax$|imul rdi, 8$/ { old = 1 }
        fn && /mov rax, \[rax\+rdi\*8\]$/ { scaled = 1 }
        END { exit !(direct && scaled && !old) }
    ' index184.s; then
        echo "step 184 index code generation test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f index184.sp index184.s

# step 185: 1バイト比較の両演算・両順序、負添字、評価順と評価回数
    cat <<'SPEOF' > char185.sp
trace = 0
def text() -> str:
    trace = trace * 10 + 1
    return "ab\xff\0"
def index(i: int) -> int:
    trace = trace * 10 + 2
    return i
def main():
    print(text()[index(0)] == "a", "\xff" == text()[index(-2)])
    print(text()[index(-1)] != "b", "\0" != text()[index(-1)])
    print(trace)
SPEOF
    if ! compile_spell char185_prog char185.sp ||
            ! out=$(./char185_prog) ||
            [ "$out" != $'true true\ntrue false\n12121212' ] ||
            [ "$(grep -c 'cmp byte ptr \[rax+rdi\],' char185_prog.s)" -ne 4 ] ||
            grep -qE 'class\$str\.__(getitem|eq|ne)__|spell_f___ensure_char_strs' char185_prog.s; then
        echo "step 185 string comparison fusion test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f char185.sp char185_prog.s char185_prog

:
:
one_debug_location_test $'def check(s: str, i: int) -> bool { return s[i] == "a"; }\ndef main() { print(check("a", 1)); }\n' "prelude.sp: 52行目"

    # 利用者からキャッシュの初期化やエントリーの差し替えを観測できる。
    :
    # 明示メソッド呼び出しはキャッシュやリテラルへの別名を変更できる。
    :
    :
    # 利用者定義の添字と比較、および長さ1以外のリテラルは従来の呼び出し。
    :

# step 186: 負の被除数、0回、内側ループと continue をまたぐ外出し
step186_source=$(cat <<'SPEOF'
def sum_step186(v: int, n: int) -> int:
    s = 0
    i = 0
    while i < n:
        s = s + v % 7
        j = 0
        while j < 2:
            s = s + i % 3
            j += 1
            continue
        i += 1
        continue
    return s
def bump_step186(rw v: int):
    v += 1
def main():
    print(sum_step186(-9, 3), sum_step186(-9, 0))
    x = 1
    y = 1
    z = 1
    p = &z
    i = 0
    a = 0
    b = 0
    c = 0
    while i < 3:
        a = a + x % 7
        b = b + y % 7
        c = c + z % 7
        x += 1
        bump_step186(y)
        *p = z + 1
        i += 1
    print(a, b, c)
    d = 0
    while i < 0:
        c += x % d
    print(c)
SPEOF
)
:

    printf '%s\n' "$step186_source" > loop186.sp
    # sum_step186 の二つの剰余はそれぞれ入口で評価し、加算は退避先を読む。
    if ! "$SPELL" -S -o loop186 loop186.sp || ! awk '
        /^spell_f_sum_step186:$/ { fn = 1 }
        /^[.]global / { fn = 0 }
        fn && /idiv rdi$/ { divs++ }
        fn && /add rax, \[rbp-[0-9]+\]$/ && divs { uses++ }
        fn && /[[:space:]]jge / && divs == tests + 1 { tests++ }
        END { exit !(divs == 2 && uses == 2 && tests == 2) }
    ' loop186.s; then
        echo "step 186 loop invariant code generation test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f loop186.sp loop186.s

# step 187: 受け手と引数を順に一度ずつ評価し、配列のコピー・借用と
# タプルの戻り値を持つ呼び出しは従来どおり扱う。
wrapper187=$(cat <<'SPEOF'
trace = 0;
class Forwarder {
    def value(self, a: int, b: int) -> int { return a * 10 + b; }
    def forward(self, a: int, b: int) -> int { return self.value(a, b); }
    def swapped(self, a: int, b: int) -> int { return self.value(b, a); }
    def change(self, a: [int]) -> int { a[0] = 9; return a[0]; }
    def copy_array(self, a: [int]) -> int { return self.change(a); }
    def update(self, rw a: [int]) { a[0] = 8; }
    def borrow_array(self, rw a: [int]) { self.update(a); }
    def pair(self) -> (int, int) { return (3, 4); }
    def tuple_result(self) -> (int, int) { return self.pair(); }
}
def receiver() -> Forwarder { trace = trace * 10 + 1; return Forwarder(); }
def digit(v: int) -> int { trace = trace * 10 + v; return v; }
def main() {
    print(receiver().forward(digit(2), digit(3)), trace);
    f = Forwarder();
    a = [1];
    print(f.swapped(2, 3), f.copy_array(a), a[0]);
    f.borrow_array(a);
    print(a[0], f.tuple_result());
    q = Deque<int>();
    q.push_back(4);
    q.push_front(3);
    h = Heap<int>();
    h.push(q.pop_back());
    h.push(q.pop_front());
    print(h.pop(), h.pop());
}
SPEOF
)
:

    printf '%s\n' "$wrapper187" > wrapper187.sp
    if ! "$SPELL" -S -o wrapper187 wrapper187.sp || ! awk '
        /^class[$]Forwarder[.]forward:$/ ||
        /^class[$]Deque[$]int[.](push_back|push_front|pop_back|pop_front):$/ ||
        /^class[$]Heap[$]int[.](push|pop):$/ { wrapper = 1 }
        /call class[$]Forwarder[.]value$/ { direct++ }
        /call class[$]Deque[$]int[.]__push_back__$/ { deque = 1 }
        /call class[$]Heap[$]int[.]__push_back__$/ { heap = 1 }
        /call class[$]Forwarder[.]swapped$/ { swapped = 1 }
        /call class[$]Forwarder[.]copy_array$/ { copy_array = 1 }
        /call class[$]Forwarder[.]borrow_array$/ { borrow_array = 1 }
        /call class[$]Forwarder[.]tuple_result$/ { tuple_result = 1 }
        END {
            exit !(!wrapper && direct == 2 && deque && heap && swapped &&
                   copy_array && borrow_array && tuple_result)
        }
    ' wrapper187.s; then
        echo "step 187 wrapper code generation test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f wrapper187.sp wrapper187.s

# step 188: 辞書順の各経路と、副作用や途中の代入を伴う比較の従来経路
compare188=$(cat <<'SPEOF'
calls = 0
def probe() -> int:
    calls += 1
    return calls
def compare_step188(a: Pos2, b: Pos2) -> bool:
    if a.x != b.x:
        return a.x < b.x
    return a.y < b.y
def effect_step188() -> bool:
    if probe() != 3:
        return probe() < 3
    return false
def mutate_step188(a: int, b: int) -> bool:
    if a != b:
        a = b + 1
        return a < b
    return false
def main():
    if !compare_step188(Pos2(-5, 9), Pos2(2, 1)): return 1
    if compare_step188(Pos2(2, 1), Pos2(-5, 9)): return 2
    if !compare_step188(Pos2(2, 1), Pos2(2, 9)): return 3
    if compare_step188(Pos2(2, 9), Pos2(2, 1)): return 4
    if !effect_step188(): return 5
    if mutate_step188(1, 2): return 6
    print(calls)
    return 0
SPEOF
)
:

    printf '%s\n' "$compare188" > compare188.sp
    if ! "$SPELL" -S -o compare188 compare188.sp || ! awk '
        /^spell_f_compare_step188:$/ { fn = 1 }
        /^[.]global / { fn = 0 }
        fn && $1 == "cmp" { comparisons++ }
        fn && prev == "je" && $1 == "setl" { reused = 1 }
        fn { prev = $1 }
        END { exit !(comparisons == 2 && reused) }
    ' compare188.s; then
        echo "step 188 comparison flag reuse test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f compare188.sp compare188.s

# step 189: 直接呼び出しと関数値呼び出しで引数レジスタの順を保つ。
:

    cat <<'SPEOF' > leaf189.sp
def add189(a: int, b: int) -> int { return a + b; }
def rw189(rw a: int, b: int) -> int { return a + b; }
def call189(a: int, b: int) -> int { return add189(a, b); }
def main() { x = 17; print(call189(1, 2), rw189(x, 5)); }
SPEOF
    if ! "$SPELL" -S -o leaf189 leaf189.sp ||
        ! "$SPELL" --debug -S -o leaf189_debug leaf189.sp ||
        ! cc -o leaf189 leaf189.s funcs.o ||
        ! leaf_output=$(./leaf189) || [ "$leaf_output" != "3 22" ] ||
        ! awk '
            /^[.]global / { fn = "" }
            /^spell_f_add189:$/ { fn = "add" }
            /^spell_f_rw189:$/ { fn = "rw" }
            /^spell_f_call189:$/ { fn = "call" }
            fn == "add" && /^[[:space:]]/ {
                if (FILENAME == "leaf189.s") {
                    lines++
                    if ($0 ~ /lea rax, \[rdi \+ rsi\]$/) lea = 1
                    if ($0 ~ /ret$/) ret = 1
                } else if ($0 ~ /push rbp$/) debug_frame = 1
            }
            FILENAME == "leaf189.s" && fn == "rw" && /push rbp$/ { rw_frame = 1 }
            FILENAME == "leaf189.s" && fn == "call" && /push rbp$/ { call_frame = 1 }
            END { exit !(lines == 2 && lea && ret && rw_frame && call_frame && debug_frame) }
        ' leaf189.s leaf189_debug.s; then
        echo "step 189 leaf frame code generation test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f leaf189.sp leaf189.s leaf189_debug.s leaf189

# step 191: 文字演算、コードの境界、従来の文字列連結。
:
:
:
:
:
:
:
:
:
:
# step 190: リファレンスの例と、両方の分岐での評価順・書き込み先
:
:
:

# step 197: 入れ子の配列は独立コピー、クラスは参照。分解と負の添え字も確認。
:

# 型不明の添え字、関数値、Heap の比較、Dict のハッシュと等値比較。
:

# 型不明の書き込み後は、現在の成分スロットが指す値を複製する。
:

# 左からの評価と、後続成分の副作用より前の格納。
:

    # 入れ子の箱と、その構造コピーに伴う箱の確保を数える。
    cat <<'SPEOF' > tcnt197.sp
def main() {
    s = 0;
    for i in 0..1000 {
        t = ((i, i + 1), 3);
        u = t;
        s += u[0][0] + u[0][1] + u[1];
    }
    print(s);
}
SPEOF
    if ! SPELL_COUNT_TUPLE_ALLOCS=1 "$SPELL" -S -o tcnt197 tcnt197.sp ||
        ! cc -o tcnt197 tcnt197.s funcs.o ||
        ! out=$(./tcnt197 2> tcnt197.err) ||
        [ "$out" != "1003000" ] ||
        ! grep -qx 'spell tuple allocs: literal=1000' tcnt197.err ||
        ! grep -qx 'spell tuple allocs: independent_copy=1000' tcnt197.err ||
        ! grep -qx 'spell tuple allocs: nested_copy=0' tcnt197.err ||
        ! awk -F= '{ total += $2 } END { exit !(total == 2000) }' tcnt197.err; then
        echo "step 197: tuple allocation test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f tcnt197.sp tcnt197.s tcnt197 tcnt197.err

    # 一時の関数戻りと、複製・上書きされた所有配列を解放する。
    one_leak_test 'def child(n: int) -> ([int], int) { return ([n; 128], n); }
def main() {
    s = 0;
    t = (child(0), 0);
    for i in 0..100000 {
        t = (child(i), i);
        u = t;
        s += u[0][0][0] + u[1];
    }
    print(s);
}' "9999900000" 65536
# step 198: 長さ・容量・NUL と、要素の独自比較を確認する。
:
:
# step 207: 容量を無視し、負数と上位バイトを含む全要素を比較する。
:
# step 202: 空・長さ超過・最初の一致・バイト添字・埋め込み NUL。
:
:

# step 208: バイト値と置換結果の独立性、長さによる実行時の経路選択。
:

# step 200: 回数式は反復前に1回評価し、continue 後も次の値を束縛する。
# 負・ゼロ回と通常終了では else を実行し、break では飛ばす。
:

# 上端を取り出した配列が本体で短くなる場合は添え字の検査を残す。
one_rangeproof_test "def main() { a = [1, 2, 3]; for i in a.len { a = [4]; print(a[i]); } return 0; }" "main" 1

# 単純な整数反復の比較はカウンタと上端の比較1つ。
    printf '%s\n' 'def sum(n: int) -> int { s = 0; for i in n { s = s + i; } return s; } def main() { return sum(3); }' > intforchk.sp
    if ! "$SPELL" -S -o intforchk intforchk.sp ||
            ! awk '
                /^spell_f_sum:/ { in_sum = 1; next }
                in_sum && /^[^[:space:].]/ { in_sum = 0 }
                in_sum && /^[[:space:]]+cmp[[:space:]]/ { comparisons++ }
                END { exit comparisons != 1 }
            ' intforchk.s; then
        echo "step 200: integer for comparison count test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f intforchk.sp intforchk.s

# step 205: if の副作用、戻り値と、ループ脱出時のスコープ解放を確認する。
:

    if ! "$SPELL" -S -o ifmergechk test_if_merge.sp || ! awk '
        /^spell_f_trim205:$/ { fn = "trim" }
        /^spell_f_loop205:$/ { fn = "loop" }
        /^[.]global / { fn = "" }
        fn == "trim" && $1 == "call" { calls++ }
        fn == "trim" && ($1 == "jmp" || ($0 ~ /mov rax, 0$/)) { extra++ }
        fn == "loop" && $1 == "jmp" { loop_jumps++ }
        END { exit !(calls == 4 && !extra && loop_jumps == 3) }
    ' ifmergechk.s; then
        echo "step 205: if merge assembly test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f ifmergechk.s

# step 204: 負添え字の比較・格納、偽側、構築済み区間和キャッシュ。
:
# 比較の右側に添え字が来る形、比較相手と右辺が異なる形、[char] の隣接バイト保護。
:
:
# 大域配列・大域添え字・rw 添え字・負添え字そのものの格納・idx_trusted 経路。
:
# 右辺の呼び出しで配列が伸びると、負添え字の格納先も変わる。
:
:
one_debug_location_test $'def main() {\n    a = [1]; i = -2; if args().len > 999 { i = 0; }; v = 9;\n    if v > a[i] {\n        a[i] = v;\n    }\n}' "（dtmp.sp: 3行目）"

    cat <<'SPEOF' > index204.sp
def update_max(rw a: [int], i: int, v: int) {
    if v > a[i] { a[i] = v; }
}
def update_min(rw a: [int], i: int, v: int) {
    if v < a[i] { a[i] = v; }
}
def clamp_trusted(rw a: [int], v: int) {
    for i in 0..a.len {
        if v > a[i] { a[i] = v; }
    }
}
def main() {
    a = [1, 2];
    update_max(a, -1, 9);
    update_min(a, -2, 0);
    clamp_trusted(a, 5);
    print(a);
}
SPEOF
    if ! "$SPELL" -S -o index204 index204.sp || ! awk '
        /^spell_f_update_max:$/ { fn = "max"; next }
        /^spell_f_update_min:$/ { fn = "min"; next }
        /^spell_f_clamp_trusted:$/ { fn = "trust"; next }
        /^[.]global / { fn = "" }
        fn == "max" && /jae __rt_spell_index_error$/ { max_checks++ }
        fn == "max" && /lea rax, \[rax\+rdi\*8\]$/ { max_addrs++ }
        fn == "max" && /cmp qword ptr \[rax\], rdi$/ { max_reads++ }
        fn == "max" && /mov \[rax\], rdi$/ { max_stores++ }
        fn == "min" && /jae __rt_spell_index_error$/ { min_checks++ }
        fn == "min" && /lea rax, \[rax\+rdi\*8\]$/ { min_addrs++ }
        fn == "min" && /cmp rsi, qword ptr \[rax\]$/ { min_reads++ }
        fn == "min" && /mov \[rax\], rdi$/ { min_stores++ }
        fn == "trust" && /__rt_spell_index_error/ { trust_checks++ }
        fn == "trust" && /lea rax, \[rax\+rdi\*8\]$/ { trust_addrs++ }
        fn == "trust" && /cmp qword ptr \[rax\], rdi$/ { trust_reads++ }
        fn == "trust" && /mov \[rax\], rdi$/ { trust_stores++ }
        END {
            exit !(max_checks == 1 && max_addrs == 1 && max_reads == 1 && max_stores == 1 &&
                   min_checks == 1 && min_addrs == 1 && min_reads == 1 && min_stores == 1 &&
                   trust_checks == 0 && trust_addrs == 1 && trust_reads == 1 && trust_stores == 1)
        }
    ' index204.s; then
        echo "step 204 index address reuse test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f index204.sp index204.s

# step 206: 直接呼び出しと整数式への展開は、結果と生成形の両方を確認する。
    cat > vcall206.sp <<'SPELL'
def subtract(a: int, b: int) -> int { return a - b; }
def divide(a: int, b: int) -> int { return a / b; }
class Callback<T> {
    op: fn(T, T) -> T;
    def __init__(self, op: fn(T, T) -> T) { self.op = op; }
}
def main() {
    def plus_one(a: int) -> int { return a + 1; }
    f = divide;
    g = subtract;
    box = Callback<int>(subtract);
    x = 9;
    print(f(-7, 3), g(x, x = 2), box.op(10, 4), plus_one(2));
}
SPELL
    if ! compile_spell vcall206 vcall206.sp ||
            [ "$(./vcall206)" != "-3 7 6 3" ] ||
            ! grep -q 'call spell_f_divide$' vcall206.s ||
            grep -Eq 'call (r11|spell_f_subtract|spell_f___lambda_[0-9]+)$' vcall206.s; then
        echo "step 206: direct function values and integer expansion failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f vcall206 vcall206.sp vcall206.s

    cat > vcall206_local.sp <<'SPELL'
def bor(a: int, b: int) -> int { return a | b; }
def main() {
    def abs_val(x: int) -> int {
        if x < 0 { return -x; }
        return x;
    }
    fo = bor;
    print(abs_val(-42), abs_val(7), fo(32, 10));
}
SPELL
    if ! compile_spell vcall206_local vcall206_local.sp ||
            [ "$(./vcall206_local)" != "42 7 42" ] ||
            ! grep -Eq 'call spell_f___lambda_[0-9]+$' vcall206_local.s ||
            ! grep -q 'xor r10d, r10d$' vcall206_local.s ||
            grep -Eq 'call (r11|spell_f_bor)$' vcall206_local.s; then
        echo "step 206: capture-free local def direct call failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f vcall206_local vcall206_local.sp vcall206_local.s

# step 209: 要素の評価回数、空配列、整数の全幅、汎用経路の評価順。
:

    printf '%s' 'def main() { a = [7] * 4; a[0] = 9; print(a[0], a[1], a.len); }' > array209.sp
    if ! compile_spell array209 array209.sp ||
            [ "$(./array209)" != "9 7 4" ] ||
            grep -Fq 'class$array$int.__mul__' array209.s; then
        echo "step 209: singleton int array repeat specialization failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f array209 array209.sp array209.s


# step 210: 境界値と、証明できないときの通常の剰余を確かめる。
step210_source=$(cat <<'SPEOF'
def bounded_step210():
    a = 0;
    b = 0;
    for i in 1 { c = (a + b) % 7; a = b; b = c; }
    print(b);
    a = 0;
    b = 6;
    for i in 1 { c = (a + b) % 7; a = b; b = c; }
    print(b);
    a = 1;
    b = 6;
    for i in 1 { c = (a + b) % 7; a = b; b = c; }
    print(b);
    a = 2147483646;
    b = 2147483646;
    for i in 1 { c = (a + b) % 2147483647; a = b; b = c; }
    print(b);
    a = 1;
    b = 6;
    while a == 1 { c = (a + b) % 7; a = b; b = c; }
    print(b);
    a = 1;
    b = 1;
    for i in 0 { c = (a + b) % 7; a = b; b = c; }
    print(b);
def change_step210(rw a: int) -> bool:
    a = -3;
    return true;
def unbounded_step210():
    a = 7;
    b = 7;
    for i in 1 { c = (a + b) % 7; a = b; b = c; }
    print(b);
    a = 9223372036854775807;
    b = 1;
    for i in 1 { c = (a + b) % 7; a = b; b = c; }
    print(b);
    a = 1;
    b = 2;
    while b == 2 && change_step210(a) {
        c = (a + b) % 7;
        a = b;
        b = c;
    }
    print(b);
    a = 1;
    b = 2;
    for i in 2 { c = (a + b) % 7; a = b; b = c; a = -10; }
    print(b);
def main():
    bounded_step210();
    unbounded_step210();
SPEOF
)
:

    printf '%s\n' "$step210_source" > mod210.sp
    if ! "$SPELL" -S -o mod210 mod210.sp || ! awk '
        /^spell_f_bounded_step210:$/ { fn = "bounded" }
        /^spell_f_unbounded_step210:$/ { fn = "unbounded" }
        /^[.]global / { fn = "" }
        fn == "bounded" && /cmovns rax, rdx$/ { subtractions++ }
        fn == "bounded" && /idiv rdi$/ { unexpected++ }
        fn == "unbounded" && /idiv rdi$/ { divisions++ }
        END { exit !(subtractions == 6 && !unexpected && divisions == 4) }
    ' mod210.s; then
        echo "step 210 conditional subtraction code generation test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f mod210.sp mod210.s
    one_nasm_test "$step210_source"

# step 211: 根と根の子をそのまま返し、長い経路は各探索で半減する。
dsu_find_source="$(cat <<'SPELL'
def main() {
    d = DSU(8);
    d._ps = [1, 2, 3, 4, 5, 6, -7, -1];
    print(d.find(6), d.find(5), d.find(-1));
    print(d._ps);
    print(d.find(0));
    print(d._ps);
    print(d.find(0));
    print(d._ps);
}
SPELL
)"
:
one_nasm_test "$dsu_find_source"
# prelude の前方にメソッドが追加されても、親と祖父の読み出し位置を照合する。
dsu_parent_line=$(awk '$0 == "        while true { p = self._ps[v];" { print NR }' ../src/prelude.sp)
dsu_grandparent_line=$(awk '$0 == "            g = self._ps[p];" { print NR }' ../src/prelude.sp)
one_debug_location_test 'def main() { d = DSU(1); print(d.find(-2)); }' "prelude.sp: ${dsu_parent_line}行目"
one_debug_location_test 'def main() { d = DSU(1); d._ps[0] = 1; print(d.find(0)); }' "prelude.sp: ${dsu_grandparent_line}行目"
one_debug_location_test 'def main() { d = DSU(2); d._ps = [1, 2]; print(d.find(0)); }' "prelude.sp: ${dsu_parent_line}行目"


    # step 212: 参照の種類と、削除できる定義の範囲を後処理単体で確認する。
    codegen_test_objects=()
    while IFS= read -r obj; do
        [ -n "$obj" ] && codegen_test_objects+=("../src/$obj")
    done < <(make -s --no-print-directory -C ../src print-common-objs)
    if ! cc -o labeltrim212 test_label_trim.c "${codegen_test_objects[@]}" || ! ./labeltrim212; then
        echo "step 212: unused local label trim failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f labeltrim212
    # step 223・224: 隣接 mov の除去条件を後処理単体で確認する。
    if ! cc -o deadmov223 test_dead_mov.c "${codegen_test_objects[@]}" || ! ./deadmov223; then
        echo "steps 223 and 224: redundant mov peephole failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f deadmov223
    one_nasm_test 'def main() { s = "a,b,c"; print(s.replace(",", "!")); }'

# step 218: 全バイト値と、16バイト境界の前後で ASCII 大文字化を確認する。
step218_source="$(cat <<'SPELL'
def check_upper(n: int, start: int) -> bool {
    bytes: [char] = [0; n];
    for i in n { bytes[i] = (start + i) % 256; }
    s = str(bytes);
    u = s.upper();
    if (u.len != n) { return false; }
    for i in n {
        c = (start + i) % 256;
        expected = c;
        if (c >= 97 && c <= 122) { expected = c - 32; }
        if (u._chars[i] != expected || s._chars[i] != c) { return false; }
    }
    return true;
}

def main() {
    for n in 34 {
        if (!check_upper(n, 95)) { print(false); return; }
    }
    print(check_upper(257, 0));
    s = "aBcdefghijklmnopqz";
    u = s.upper();
    u.__setitem__(0, "X");
    s.__setitem__(1, "y");
    print(s, u);
}
SPELL
)"
:
one_nasm_test "$step218_source"
    one_reach_test 'def main() { print("abc".upper()); }' '__rt_spell_str_upper' 'class$str.len'
    one_reach_test 'def main() { print("ABC".lower()); }' 'class$str.lower' '__rt_spell_str_upper'
:

# step 221: 空、単要素、偶数長、奇数長と 64 ビット加算を確認する。
step221_source="$(cat <<'SPELL'
calls = 0;
def values() -> [int] {
    calls += 1;
    return [5000000000, -7000000000, 42];
}
def main() {
    empty: [int] = [];
    a = [5000000000];
    a.append(-7000000000);
    a.append(42);
    print(empty.sum(), [-5000000000].sum(), [5000000000, 42].sum());
    print(a.sum(), a[0], values().sum(), calls);
    print([i * 2 i@4].sum());
    print(["ab", "cd"].sum());
}
SPELL
)"
:
one_nasm_test "$step221_source"
    :
    :
    :
    one_reach_test 'def main() { print([1, 2, 3].sum()); }' '__rt_spell_int_array_sum' 'class$array$int.sum'
    one_reach_test 'def main() { a = [1, 2, 3]; print(a.sum(0..2), [i * 2 i@4].sum()); }' '__rt_spell_rangesum' '__rt_spell_int_array_sum'

# step 222: 符号付き 64 ビット比較、論理長、レシーバの評価回数。
step222_source="$(cat <<'SPELL'
calls = 0;
def values() -> [int] {
    calls += 1;
    return [-7, 5000000000, -1, 5000000000];
}
def main() {
    a: [int] = [];
    a.append(-5000000000);
    print(a.max());
    a.append(-6000000000);
    a.append(-3);
    print(a.max(), a.min(), a[0], a.len);
    print(values().max(), calls);
    print(["ab", "cd", "aa"].max());
}
SPELL
)"
:
one_nasm_test "$step222_source"
step222_empty='def main() { a: [int] = []; print(a.max()); }'
:
step222_first_line=$(awk '/def max\(ro self\) -> T/ {print NR + 1}' ../src/prelude.sp)
one_debug_location_test "$step222_empty" "prelude.sp: ${step222_first_line}行目"
    :
    one_reach_test 'def main() { print([1, 2, 3].max()); }' '__rt_spell_int_array_max' 'class$array$int.min'
    one_reach_test 'def main() { print([1, 2, 3].min(), ["a", "b"].max()); }' 'class$array$int.min' '__rt_spell_int_array_max'

# step 227: 条件を先に一度だけ評価し、選んだ枝だけを評価する。
step227_source="$(cat test_conditional.sp)"
    :
    one_nasm_test "$step227_source"
    one_leak_test 'def main() { i = 0; while ([i; 10000] if i < 1000 else [0])[0] < 999: { i += 1; } print(i); }' "999" 65536

# step 239: 値セマンティクスと、入口コピー・終了時解放の生成形。
    step239_source="$(cat test_implicit_ro.sp)"
    :
    one_nasm_test "$step239_source"
    # 最終使用の引数でも呼び出し元が解放する。関数値の呼び先は実行時に決まる。
    one_leak_test 'def first(a: [int]) -> int { return a[0]; }
def direct(i: int) -> int { a = [i; 100000]; return first(a); }
def indirect(f: fn([int]) -> int, i: int) -> int { a = [i; 100000]; return f(a); }
def main() { s = 0; i@150: { s += direct(i) + indirect(first, i); } print(s); }' "22350" 65536
    if ! "$SPELL" -S -o implicit_ro test_implicit_ro.sp ||
       ! awk '
           /^\.global / { fn = $2 }
           /^spell_f_/ { seen[fn] = 1 }
           /call __rt_spell_copy_array$/ { copies[fn]++ }
           /call __rt_spell_free_array$/ { drops[fn]++ }
           END {
               split("read nested chars write", borrowed)
               for (i in borrowed) {
                   fn = "spell_f_" borrowed[i] "239"
                   if (!seen[fn] || copies[fn] || drops[fn]) exit 1
               }
               split("mutate recurse even odd capture field through alias pointer identity escape", owned)
               for (i in owned) {
                   fn = "spell_f_" owned[i] "239"
                   if (!seen[fn] || !copies[fn]) exit 1
               }
           }
        ' implicit_ro.s; then
        echo "step 239: unexpected array copy or drop in generated functions"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    rm -f implicit_ro.s

# step 243: 推定は ASM を生成せず、既知部分と未推定理由を表示する。
complexity_tmp=$(mktemp -d)
for complexity_case in test_complexity test_complexity_top; do
    if [ -z "$complexity_tmp" ] \
        || ! "$SPELL" --complexity -o "$complexity_tmp/program" "$complexity_case.sp" > "$complexity_tmp/actual" \
        || ! diff -u "$complexity_case.expected" "$complexity_tmp/actual" \
        || [ -e "$complexity_tmp/program.s" ] || [ -e "$complexity_tmp/program" ]; then
        echo "step 243: unexpected complexity report or generated output ($complexity_case)"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
done
if [ -n "$complexity_tmp" ]; then
    rm -f "$complexity_tmp/actual"
    rmdir "$complexity_tmp"
fi
if ! python3 test_complexity_limits.py; then
    echo "step 268: unexpected whole-program complexity report"
    fail_count=$((fail_count+1))
fi
n=$((n+1))

if ! python3 test_complexity_lsp.py; then
    echo "step 243: unexpected complexity hover"
    fail_count=$((fail_count+1))
fi
n=$((n+1))

if ! python3 test_bounds_lsp.py; then
    echo "step 248: unexpected bounds diagnostics"
    fail_count=$((fail_count+1))
fi
n=$((n+1))

if ! python3 test_token_pos.py; then
    echo "step 273: unexpected string token diagnostic position"
    fail_count=$((fail_count+1))
fi
n=$((n+1))

if ! python3 test_oob_warning.py; then
    echo "step 269: unexpected CLI out-of-bounds warnings"
    fail_count=$((fail_count+1))
fi
n=$((n+1))

    if ! python3 test_input_constraints.py; then
        echo "step 262: input constraint test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    if ! python3 test_stored_bounds.py; then
        echo "step 263: stored-value bounds test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    if ! python3 test_flow_bounds.py; then
        echo "step 265: range proof flow test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))
    if ! python3 test_run_mode.py; then
        echo "run mode CLI test failed"
        fail_count=$((fail_count+1))
    fi
    n=$((n+1))

# step 253 / 258: /^ と添え字内の % のゼロ除数は / と同じ終了状態になる。
ceil_zero_dir=$(mktemp -d)
ceil_zero_ok=1
for op in / '/^' %; do
    if [ "$op" = "%" ]; then
        printf 'def main() { a: [int] = []; print(a[1 %% a.len]); }\n' > "$ceil_zero_dir/input.sp"
    else
        printf 'def main() { b = 0; print(1 %s b); }\n' "$op" > "$ceil_zero_dir/input.sp"
    fi
    if ! compile_spell "$ceil_zero_dir/program" "$ceil_zero_dir/input.sp"; then
        ceil_zero_ok=0
        break
    fi
    ("$ceil_zero_dir/program" > /dev/null 2>&1) 2>/dev/null
    status=$?
    case "$op" in
        /) floor_zero_status=$status ;;
        "/^") ceil_zero_status=$status ;;
        %) mod_zero_status=$status ;;
    esac
done
if [ "$ceil_zero_ok" != 1 ] || [ "$floor_zero_status" = 0 ] || [ "$floor_zero_status" != "$ceil_zero_status" ] \
        || [ "$floor_zero_status" != "$mod_zero_status" ]; then
    echo "step 253 / 258: division by zero behavior differs"
    fail_count=$((fail_count+1))
fi
rm -rf "$ceil_zero_dir"
n=$((n+1))

# step 279: Pos2 / Pos3 の距離。dist2 はユークリッド距離の2乗、
# manhattan は成分の差の絶対値の和で、引数なしは原点から。
# 2点の順序に依らず、受け手と引数は書き換わらない。32 bit を超える
# 値もそのまま int で求まる
:
:
:
:

# step 281: Pos2 / Pos3 は Pos<2> / Pos<3> の別名で、同じ型として混ぜて使える
:
# step 281: 統一後の Pos の全操作（2次元と3次元）
:
:
# step 281: 利用者のクラスでの数値の型パラメータ。値としての N、型との併用、
# 引数からの推論、入れ子、次元の入れ替え、ラムダと f-string の中の N
:
# step 281: クラス本体の if（コロン形・elif・else）とメソッドの中の if。
# 残らない側は検査されず、フィールドの位置は実体ごとに詰まる
:
:
# step 281: 実体に無い配列フィールドを解放しない
:
# step 281: 型の別名は宣言より前でも使え、type は普通の名前のまま使える
:
# step 281: リテラルのキーは、統一後もヒープに実体を作らずに探す
one_dict_keyproj_test "d: Dict<Pos<3>, int> = Dict(zero_int); d[{1, 2, 3}]++;" 1
if ! python3 test_const_generic_lsp.py; then
    fail_count=$((fail_count+1))
fi
n=$((n+1))

echo $(($n-$fail_count)) / $n tests passed.
if [ $fail_count -eq 0 ]; then
    exit 0
else
    exit 1
fi
