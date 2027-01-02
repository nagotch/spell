#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <setjmp.h>
#include <limits.h>
#include "common/context.h"

typedef struct Field Field;
typedef struct Class Class;
typedef struct Function Function;
typedef struct EnumVariant EnumVariant;

typedef enum {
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
} Keyword;

typedef enum {
    TK_NUM,
    TK_SYMBOL,
    TK_EOF,
    TK_IDENT,
    TK_KEYWORD,
    TK_STR,
    // f-string リテラル。TK_STR と違い、str はソース内の
    // `f` の位置を指し、len はリテラル全体（`f` と引用符を含む）の
    // 長さ。内側の分割とデコードはパーサが行う
    TK_FSTR,
    TK_FLOAT,
} TokenKind;
typedef struct Token Token;
struct Token {
    TokenKind kind;
    Keyword keyword;
    long val;
    double fval;
    char* str;
    int len;
    int line;
    char* line_start; // 行の先頭（字下げの判定用。合成トークンは NULL のことがある）
    // TK_STR だけが使う、ソース上の長さ（引用符とエスケープを含む）。
    // len はデコード後の長さなので、診断の終端には使えない
    int src_len;
    Token* prev;
    Token *next;
    // この読み取りの時点では未束縛で、後の代入が名前を束縛した
    // 場合の、その代入先（診断の行番号用）
    Token* bound_by;
    // トップレベルの読み取りより後で、この名前のグローバルを束縛する代入先
    Token* global_bound_by;
};

typedef enum {
    OP_ADD,
    OP_SUB,
    OP_MUL,
    OP_DIV,
    OP_EQ,
    OP_NE,
    OP_LT,
    OP_LE,
    OP_MOD,
    OP_AND,
    OP_OR,
    // 冪乗。パーサと複合代入の受け渡しにだけ現れ、
    // 型検査で int 同士なら ND_POW へ、クラスなら `__pow__` 呼び出しへ
    // 作り替えられるため、コード生成には現れない
    OP_POW,
    // 分数演算子 `//`。パーサと複合代入の受け渡しにだけ
    // 現れ、型検査で被演算子を frac 化して frac の `__div__` 呼び出し
    // へ作り替えられるため、コード生成には現れない
    OP_FDIV,
    OP_CEILDIV,
    // 所属判定 `in` / `not in`。パーサから型検査までの
    // 受け渡しにだけ現れ、型検査で右辺（容器）の `__contains__`
    // 呼び出しへ作り替えられる（`not in` はその否定を単項 `!` で
    // 包む）ため、コード生成には現れない
    OP_IN,
    OP_NOTIN,
    // ビット演算。int 同士だけに使え、クラスへの
    // dunder 委譲はしない
    OP_BITAND,
    OP_BITOR,
    OP_BITXOR,
    OP_SHL,
    OP_SHR,
    // 巻き戻り整数演算（オーバーフロー検査なし）: `+%`, `-%`, `*%`
    OP_WADD,
    OP_WSUB,
    OP_WMUL,
} BinOp;
typedef enum {
    OP_ADDR,
    OP_DEREF,
    OP_NOT,
    // ビット反転 `~x`
    OP_BITNOT,
    // int の `x.popcount`（popcnt 命令）と `x.ctz`（bsf 命令。x == 0 は 64）。
    // prelude の int メソッドの呼び出しを型検査がこの単項演算へ書き換える
    OP_POPCOUNT,
    OP_CTZ,
    // 0 でないと分かっている値の ctz（bsf だけで、0 の場合分けを出さない）。
    // `for i in mask.bits` の展開だけが作る
    OP_CTZNZ,
} UnaryOp;
typedef union {
    BinOp binop;
    UnaryOp unop;
} Op;

// ジェネリックなクラスの型パラメータ・型引数の上限
#define MAX_TPARAMS 16
// 関数・メソッドの引数配列の容量（System V AMD64 ABI で 7 個目以降はスタック渡し）
#define MAX_PARAMS 32
enum { ESCAPE_NO, ESCAPE_RETURN, ESCAPE_YES };

typedef enum {
    TY_UNKNOWN,
    TY_INT,
    TY_I32,
    TY_U8,
    TY_ARRAY,
    TY_CLASS,
    TY_VAR,
    TY_FUNC,
    // `&` が生む「アドレス」の味付け。型注釈や構文には
    // 現れず、typecheck の内部だけで使う。elem が指す先の型
    // （不明なら NULL）。実行時の実体は int と同じ
    TY_ADDR,
    // 配列の要素の格納形式としての char。値の型では
    // なく、`[char]` の要素としてだけ現れる。要素は1バイトで格納
    // され、読むと int の文字コード（0〜255）になる
    TY_CHAR,
    // 飽和する無限大を持つ int の拡張型。値の集合は
    // 有限の整数＋±INF で、表現は int と同じ1つの64ビット語。
    // INF の内部表現は SPELL_INF_VALUE（2^62）で、有限値の範囲は
    // [-INF, INF] に保たれる（生成される全ての inf 値がこの範囲に
    // 収まるよう、演算は飽和し、int からの変換はクランプする）。
    // 順序は通常の整数の順序そのものなので、比較と min/max は
    // 通常の int 演算のまま正しい
    TY_INF,
    // 値を返さない関数の戻り型。`-> void` の注釈でのみ
    // 現れ、推論でも「明示 return が無い関数」はこの型に確定する。
    // 値の型ではないため、式の値として現れたら型検査で止める
    TY_VOID,
    // タプル型。要素の型と個数で同一性が決まる構造的な
    // 型。値は要素スロットを並べたヒープレコード（先頭が要素0）で、
    // 束縛ではスロットごとのコピー（要素は各要素型の規則に従う）、
    // スコープ終了ではレコードと配列要素を解放する、配列に準じた
    // 値セマンティクスを持つ。要素は不変で、添え字は定数だけ。
    // 要素型の並びは Type.elems / Type.count に持つ（上限16個）
    TY_TUPLE,
    // 数値の型引数。`Pos<2>` の 2 のように、型引数の並び
    // （Type.targs / Class.targs）の中にだけ現れる。値は Type.val に
    // 持ち、値の型ではないので変数や式の型になることはない
    TY_NUM,
    // IEEE 754 倍精度浮動小数点数 (f64)。実行時表現は 64 ビットのビット列。
    TY_FLOAT,
} TypeKind;

// タプルの要素数の実装上限
#define SPELL_TUPLE_MAX 16

// inf 型の INF の内部表現。2^62 を選ぶ理由: 有限値の
// 範囲として ±4×10^18 級を確保しつつ、飽和加算のオーバーフロー
// 判定（符号反転で検出できる通常の int64 演算）に乗るため。
// int の最大値（2^63-1）より小さいので、int → inf の変換で
// |x| > INF の値は ±INF へ飽和する（型の意味論として定義済み）
#define SPELL_INF_VALUE 4611686018427387904L
typedef struct Type Type;
struct Type {
    TypeKind kind;
    Type* elem;
    Class* klass;
    Type* targs[MAX_TPARAMS];
    int targ_count;
    char* name;
    int len;
    // TY_FUNC のときだけ使う: 引数の型と戻り値の型
    Type* func_params[MAX_PARAMS];
    int func_nparams;
    Type* func_ret;
    // 数値文脈だけで int と既定した引数のビットマスク
    // （診断で「int と既定した」ことを案内するためだけに使い、
    // 型の同一性判定には含めない）
    uint64_t func_param_defaulted;
    // TY_TUPLE のときだけ使う: 要素型の並び（malloc した配列）と
    // 要素数。並びは不変として共有する
    Type** elems;
    int count;
    // TY_NUM のときだけ使う: 数値の型引数の値
    long val;
};

// ---- 格納レイアウト問い合わせ層 ----
//
// 型の意味（TypeKind）と、値が格納場所で占める形を分ける。
// inline_eligible はインライン化してよい候補かどうか（型だけで決まる
// 判定）、inline_active は指定した格納場所で実際にインライン格納か
// どうかを表す。2〜4ワードのスカラタプルは、ローカル・一時領域・
// 配列要素・関数境界（引数・戻り値）・グローバル・クラスフィールド・
// ラムダ捕捉環境でインライン化する。
// 同じ型でも格納場所によって
// 実レイアウトが異なる（char は配列要素では1バイト、単独値・
// フィールドでは1ワード）ので、実レイアウトの問い合わせは必ず
// 格納場所（LayoutPlace）と組で行う。
#define SPELL_LAYOUT_INLINE_MAX_WORDS 4

// 値が置かれる格納場所。実レイアウトは型と場所の組で決まる
typedef enum {
    // ローカル変数・一時スロット等の単独値の格納
    LAYOUT_PLACE_LOCAL = 0,
    // 配列の要素としての格納（[char] の1バイト化はここだけ）
    LAYOUT_PLACE_ARRAY_ELEM,
    // クラスフィールドとしての格納
    LAYOUT_PLACE_FIELD,
    // クロージャ捕捉環境のスロット
    LAYOUT_PLACE_CAPTURE,
    // グローバル変数の格納
    LAYOUT_PLACE_GLOBAL,
    // 関数境界（引数・戻り値の受け渡し）
    LAYOUT_PLACE_BOUNDARY,
} LayoutPlace;

typedef enum {
    // スカラ・参照・関数値など、ワードをそのまま写せばよい値
    LAYOUT_COPY_BITWISE = 0,
    // 配列の構造複製が必要な値
    LAYOUT_COPY_ARRAY,
    // タプルレコードのスロットごとの複製が必要な値。ND_TCOPY は
    // 「独立コピーが必要」という意味だけを持ち、複製の実体は
    // レイアウトが決める（インライン格納はワード複写なので BITWISE）
    LAYOUT_COPY_TUPLE_RECORD,
    // クラス実体への参照。束縛では参照だけが写り、実体は共有される
    LAYOUT_COPY_REFERENCE,
} LayoutCopyKind;

typedef struct {
    // 値そのものの論理ワード数。タプルは成分ごとに1ワード。
    // void は0、それ以外（[char] の要素を含む）は1
    int logical_words;
    // 指定した格納場所で占めるバイト数（単独格納サイズ）。void は0、
    // インラインタプルは成分ワード数ぶん（グローバルとフィールドは
    // 参照ワードを1つ加える）、それ以外は1ワード。char も単独値・
    // フィールドでは1ワードで、1バイトになるのは配列要素のストライドだけ
    int storage_bytes;
    // この型を要素とする配列での要素ストライド。単独格納サイズとは
    // 別の問い合わせであり、現行で食い違うのは char（1バイト）だけ
    int array_elem_stride_bytes;
    // 指定した格納場所での整列要件
    int alignment_bytes;
    // インライン化候補か（2〜4ワードの int / inf / bool 成分だけから
    // なるタプル）。型だけで決まる判定で、格納場所によらない
    bool inline_eligible;
    // 指定した格納場所でインライン格納が有効か
    bool inline_active;
    LayoutCopyKind copy_kind;
    // 配列・タプルのように、値そのものが所有する格納を伴うか。
    // クラス参照の生成所有とは別概念
    bool owns_value_storage;
} TypeLayout;

// 格納場所ごとの実レイアウト。候補判定（type_inline_eligible）とは
// 別の問い合わせであり、場所を省略する入口は用意しない
TypeLayout type_layout_at(Type* type, LayoutPlace place);
// この型を要素とする配列での要素ストライド。char だけ1バイト
int layout_array_elem_stride_bytes(Type* elem_type);
bool type_is_inline_scalar(const Type* type);
bool type_is_value_class(Type* type);
bool type_is_scalar_value_class(Type* type);
// 呼び出し中の受け手が指しうるため、要素の旧値を解放できない型か（effect.c）
bool effect_scalar_slots_pinned(Type* type);
// 解放ヘルパがピンを調べる型か（effect.c）。呼び出し中の受け手の実体になりうる
bool effect_record_pinned(Type* type);
// 要素の格納場所を `rw self` が借りうる型か（effect.c）。この型の配列は、
// 伸びるときに古いブロックを解放しない
bool effect_slot_borrowed(Type* elem);
bool type_is_owned_class(Type* type);
bool is_str_type(Type* t);
// str 実体の共有数の位置（`_chars` の直後）と、解放しない str の共有数
enum { STR_COUNT_OFFSET = 8 };
#define STR_COUNT_IMMORTAL (1L << 62)
bool type_is_enum_class(Type* type);
EnumVariant* find_enum_variant(Class* klass, const char* name, int len);
EnumVariant* find_any_enum_variant(const char* name, int len, Class** out_klass);
bool type_inline_eligible(Type* type);
int layout_word_bytes(void);
int layout_stack_words(int bytes);
int layout_align_frame_bytes(int bytes);
int layout_frame_slot_index(int offset);
int layout_frame_slot_offset(int index);
int layout_next_frame_offset(int offset);
int layout_frame_offset_after(int offset, int slots);
int layout_param_offset(int index);
int layout_param_index(int offset);
int layout_param_area_bytes(int nparams);
int layout_capture_offset(int index);
int layout_closure_capture_offset(int env_offset);
int layout_capture_bytes(Type* type);
int layout_array_header_bytes(void);
// 区間和キャッシュ有効時の配列ヘッダは
// [cache][cap][len] の3ワード、無効時は従来の [cap][len]。
// cap / len の要素0からの距離（-16 / -8）は両形で同じで、
// ブロック先頭からのオフセットだけがずれる
bool layout_rangesum_cache_active(void);
int layout_array_cap_offset(void);
int layout_array_len_offset(void);
int layout_array_block_bytes(int length, int elem_stride);
int layout_array_elem_stride(Type* array_type);
int layout_array_elem_offset(int index, int elem_stride);
int layout_tuple_record_bytes(Type* tuple_type);
int layout_tuple_component_offset(int index);
int layout_tuple_payload_offset(Type* tuple_type, int index);
int layout_field_bytes(Type* field_type);
int layout_class_instance_bytes(Class* klass);
Type* enum_payload_type(Type* type, EnumVariant* variant, int index);

// 束縛・格納・所有移転・借用の区別。同じ「代入」でも、
// 独立コピーを作るのか、所有だけを移すのか、格納場所を借りるだけ
// なのかをコード上で明示する。特に ND_COPY / ND_TCOPY は常に
// TRANSFER_INDEPENDENT_COPY で、格納形式が変わっても意味は変わらない
typedef enum {
    TRANSFER_UNSPECIFIED = 0,
    // スカラ・参照などをそのまま写す
    TRANSFER_BITWISE,
    // 受け手が独立に所有できるよう、値そのものを複製する
    TRANSFER_INDEPENDENT_COPY,
    // 複製せず、所有だけを受け手へ移す（フレッシュ値・ムーブ最適化）
    TRANSFER_OWNERSHIP,
    // 所有を移さず、元の格納場所を借りる（ro / rw 引数、ループ葉、
    // 内部の場所退避など）
    TRANSFER_BORROW,
} ValueTransferKind;

ValueTransferKind layout_bind_transfer_kind(Type* type, bool fresh, bool borrowed);

// タプルレコード確保の分類。
// SPELL_COUNT_TUPLE_ALLOCS 有効時にだけ生成コードへカウンタが入る。
// ND_TBOX の val にもこの分類を入れる
enum {
    TUPLE_ALLOC_LITERAL = 0,
    TUPLE_ALLOC_INDEPENDENT_COPY,
    TUPLE_ALLOC_PARAM_COPY,
    TUPLE_ALLOC_FILL_COPY,
    TUPLE_ALLOC_CAPTURE_COPY,
    TUPLE_ALLOC_NESTED_COPY,
    TUPLE_ALLOC_ARRAY_ELEM_COPY,
    TUPLE_ALLOC_OTHER_COPY,
    TUPLE_ALLOC_RETURN_BOX,
    TUPLE_ALLOC_BOXED_STORE,
    TUPLE_ALLOC_BOUNDARY_BOX,
    TUPLE_ALLOC_CATEGORY_COUNT,
};

// ラムダが外側の変数を捕まえた記録。環境ブロック内のスロットと、
// 捕まえ元の場所（外側関数のローカル、または外側ラムダの環境スロット）を結ぶ
typedef struct Capture Capture;
struct Capture {
    char* name;
    int len;
    int src_offset;
    bool src_is_env;
    Capture* src_cap;
    int env_offset;
    // インライン対象タプルの捕捉を複数ワード展開するときの
    // 環境ブロック内実バイトオフセット（env_offset はパース時の識別IDを保つ）
    int env_byte_offset;
    bool keep_tuple_box;
    Type* type;
    Capture* next;
    // `rw` の借用: 環境には値の複製でなく、外側の変数のアドレスを置く
    bool by_ref;
    // ラムダが生きている間は元の値が変わらないので、複製せず同じ実体を指す
    // （llvm/closures.h）
    bool borrowed;
    // `rw` を持つ関数値の捕捉。これを持つ関数も値として持ち出せない
    bool restricted;
    // この捕捉を使う箇所の数。`x = v` の代入先として解決しただけの
    // 捕捉は 0 に戻り、捨てる
    int refs;
};

// 関数が `rw` で借りたグローバル
typedef struct RwName RwName;
struct RwName {
    char* name;
    int len;
    Token* tok;
    RwName* next;
};

// コンパイラ組み込みプリミティブ。セルフホスト向けに、
// ドライバ層の機能（argv・ファイル入出力・stderr・終了）を [char]
// 配列と int だけで扱える形で用意する。呼び出しは typecheck が
// この列挙で印を付け、codegen がランタイムヘルパ（__rt_spell_*）への
// 呼び出しとして出す。名前は予約済みの `__spell_` 名前空間に置く
typedef enum {
    BUILTIN_NONE = 0,
    BUILTIN_ARGC,
    BUILTIN_ARGV_CHARS,
    BUILTIN_READ_FILE_CHARS,
    BUILTIN_WRITE_FILE_CHARS,
    BUILTIN_STDERR_CHARS,
    BUILTIN_EXIT,
    BUILTIN_READ_STDIN_CHARS,
    BUILTIN_INT_TO_STR,
    BUILTIN_PRINT_INT,
    // 改行を付けない版。複数の値を持つ print が整数を出すのに使う
    BUILTIN_PRINT_INT_NONL,
    BUILTIN_CHAR_ARRAY_EQ,
    BUILTIN_STR_FIND,
    BUILTIN_INT_ARRAY_EQ,
    BUILTIN_STR_LT,
    BUILTIN_STR_UPPER,
    BUILTIN_STR_LOWER,
    BUILTIN_STR_SLICE,

    BUILTIN_PRINT_STR,
    BUILTIN_INT_ARRAY_COUNT,
    BUILTIN_INT_ARRAY_SLICE,
    BUILTIN_INT_ARRAY_SUM,
    BUILTIN_INT_ARRAY_MAX,
    BUILTIN_INT_ARRAY_MIN,
    BUILTIN_INT_ARRAY_REV,
    BUILTIN_INT_ARRAY_ADD,
    BUILTIN_INT_ARRAY_MUL,
    BUILTIN_INT_ARRAY_LT,
    BUILTIN_INT_ARRAY_HASH,
    BUILTIN_INT_ARRAY_CONTAINS,
    BUILTIN_STDIN_CHAR,
    BUILTIN_FLOAT_TO_STR,
    BUILTIN_ARRAY_SHRINK,
    BUILTIN_STR_TO_FLOAT,
    BUILTIN_STR_JOIN,
    BUILTIN_STR_ADD,
    BUILTIN_STR_STARTS_WITH,
    BUILTIN_STR_ENDS_WITH,
    BUILTIN_STR_COUNT,
    BUILTIN_STR_STRIP,
    BUILTIN_STR_REV,
    BUILTIN_STR_TO_INT,
    BUILTIN_STR_HASH,
    BUILTIN_STR_MUL,
    BUILTIN_STR_REPLACE,
    BUILTIN_STR_OWN,
    BUILTIN_STR_WRITEBACK,
    BUILTIN_STR_PIN,
    BUILTIN_STR_APPEND,
    BUILTIN_STR_ARRAY_SHRINK,
    BUILTIN_WIDEN_INT_ARRAY,
    // `a + b + c` をまとめた連結。引数は連結する配列の並び。
    // LLVM バックエンドの後段解析が作る
    BUILTIN_ARRAY_CONCAT,
    // 実行ごとに変わる 64 ビット値（カーネルが起動時に渡す AT_RANDOM）
    BUILTIN_HASH_SEED,
} SpellBuiltin;

typedef enum {
    ND_NUM,
    ND_ASSIGN, 
    ND_LVAR,
    ND_GVAR,
    ND_RETURN,
    ND_IF,
    ND_CONDITIONAL,
    ND_WHILE,
    ND_FOR,
    ND_BLOCK,
    ND_FUNCALL,
    ND_ARRAY,
    ND_INDEX,
    ND_LEN,
    ND_NEWARRAY,
    ND_BINOP,
    ND_UNARY,
    ND_OPASSIGN,
    ND_BREAK,
    ND_CONTINUE,
    ND_MEMBER,
    ND_MCALL,
    ND_MULTIASSIGN,
    ND_EXCHANGE,
    ND_EXCHANGE_SLOTS,  // スロット交換。body は配列向けのコピー経路
    // 分解代入の対象グループ。`a, (b, c) = ...` の括弧
    // グループを parse がこの種別で運ぶ。body が子対象の並び（葉か
    // 入れ子の ND_TGROUP）。型検査の check_multiassign が展開して
    // 消費するため、codegen には残らない
    ND_TGROUP,
    // 分解代入の配列長チェック。left_child が配列、
    // val が期待する要素数。文として評価され、長さが合わなければ
    // 実行時エラー（__rt_spell_unpack_error）になる
    ND_UNPACK_LEN,
    // タプルリテラル。args が要素の並び、array_len が
    // 要素数、type がタプル型。インライン対象なら codegen は
    // フレーム上の一時領域へ成分を書き、そのアドレスを返す。
    // 対象外なら従来どおりヒープレコードを確保する
    ND_TUPLE,
    // タプルの定数添え字。left_child がタプル値、val が
    // 正規化済みの要素番号。型検査が ND_INDEX から作り替える
    // （動的添え字と範囲外はコンパイルエラー）。codegen は範囲
    // チェックなしでスロットを読む
    ND_TINDEX,
    // タプルの束縛コピー。ND_COPY のタプル版で、
    // 「独立コピーが必要」という意味を持つ。インライン対象では
    // フレーム上の一時領域へ成分ワードを写してそのアドレスを返し、
    // 対象外では子のレコードをスロットごとに複製する（配列要素は
    // 構造複製、タプル要素は再帰複製、クラス要素は参照のまま）。
    // type がタプル型
    ND_TCOPY,
    // インラインタプルの明示的な箱詰め。子はタプル成分が
    // 連続して並ぶ領域（インライン格納・一時領域・既存レコード）の
    // アドレスを返し、このノードは成分を新しいヒープレコードへ写して
    // そのポインタを返す。フィールド・グローバル・捕捉・戻り値・
    // 外側タプル成分など、1ワードのポインタ格納へ逃げる境界でだけ
    // 型検査が差し込む。val は確保分類（TUPLE_ALLOC_*）
    ND_TBOX,
    // Dict リテラル。args がキーと値を交互に並べた列
    // （k1, v1, k2, v2, ...）、array_len が組の数。型検査が
    // Dict の構築＋ setitem の並び＋一時スロット読みの ND_BLOCK へ
    // 書き換えるため、codegen には残らない
    ND_DICTLIT,
    ND_CHAIN,
    // `in` / `in<型>` / `in_line`。型検査が期待型に従って、読み取り
    // 関数の呼び出し・タプル・構築へ書き換える（typecheck/input.c）。
    // val が 2 なら in_line。型の明示は ctor_targs[0]、args が個数式
    ND_INPUT,
    // 型検査前に desugar が正規形へ変換する。
    ND_INPUT_STMT,
    ND_INPUT_CONSTRAINT,
    ND_ASSERT,
    ND_CONSTRAINT_VALUE,
    ND_MULTI_INPUT,
    ND_INPUT_COUNT,
    ND_INPUT_TARGET,
    ND_TESTCASE_DRIVER,
    // ケースの終わりに、そのケースで作ったグローバル（case_reset_vars）を
    // 解放してゼロへ戻す。desugar が駆動ループの本体へ置く
    ND_CASE_RESET,
    ND_STRLIT,
    ND_PRINT_SUGAR,
    ND_EXIT_SUGAR,
    ND_YN_SUGAR,
    ND_READ_DEC,
    ND_COUNT_FOR,
    ND_FOREVER,
    ND_POSLIT,
    ND_RANGE_SUGAR,
    ND_SIGN_SUGAR,
    ND_LOOP_UNPACK,
    ND_FUNCREF,
    ND_LAMBDA,
    ND_VCALL,
    ND_CAPVAR,
    // 配列への append。typecheck が配列型レシーバへの
    // `append` メソッド呼び出しをこの組み込みノードへ書き換える。
    // left_child = 代入可能な対象（スロット）、args = 追加する値（1個）
    ND_APPEND,
    // 矢印演算子。`A <- B` が ND_ARROW_L、`A -> B` が
    // ND_ARROW_R。パース時点では型が分からないためこの形で運び、
    // typecheck がオペランドの型で dunder 呼び出し・代入・int の
    // 比較へ書き換える（書き換え後は残らない）
    ND_ARROW_L,
    ND_ARROW_R,
    // 数値の型パラメータの参照。`class Pos<N: ...>` の
    // 本体の式に書いた `N`。実体化の複製（clone_node）で ND_NUM に
    // 置き換わるため、テンプレートの外（型検査以降）には現れない
    ND_TPARAM,
    // 真理値リテラル。式の位置の `true` / `false` / `T` / `F`
    // をパーサがこの種別に変換する。val が 1（真）か 0（偽）で、型は
    // prelude の bool クラス。型の位置やメンバ名は対象外
    ND_BOOL,
    // 安全添え字。`対象?[添え字][添え字]...` をパーサが
    // この種別で運ぶ。left_child が対象、args が添え字の並び、
    // array_len が角括弧の個数、offset が型検査の書き換えで使う
    // 一時スロット列の先頭。typecheck が範囲チェック（bool）と
    // 通常の添え字・論理演算へ書き換えるため、codegen には残らない
    ND_SAFEIDX,
    // スライス。`対象[lo:hi]`（端は省略可）をパーサが
    // この種別で運ぶ。left_child が対象、right_child が下限の式
    // （省略時は NULL）、args が上限の式（省略時は NULL）、offset が
    // 型検査の書き換えで使う一時スロット列の先頭（対象・下限・
    // 上限の3枠）。typecheck が境界を正規化して prelude の
    // `__slice__(lo, hi)` 呼び出しへ書き換えるため、codegen には
    // 残らない
    ND_SLICE,
    // f-string。`f"....{式}...."` をパーサがこの種別で
    // 運ぶ。args が部品（文字列リテラルのノードと式ノード）の並び。
    // typecheck が各式部品を print と同じ `__str__` 変換で包み、
    // str の `+` の連鎖へ書き換えるため、codegen には残らない
    ND_FSTR,
    // 内包表記。`[要素式 for 変数 in 対象 if 条件]` と
    // 糖衣形 `[要素式 変数@対象 if 条件]` をパーサがこの種別で運ぶ。
    // init が反復対象、left_child がループ変数（内包表記専用
    // スロットの ND_LVAR）、right_child が要素式、cond が条件の
    // 並び（複数 if は next でつなぐ。無ければ NULL）、offset が
    // イテレータスロット、val が結果スロット。typecheck が for 文と
    // 同じ部品で ND_BLOCK へ書き換えるため、codegen には残らない
    ND_COMPREHENSION,
    // 配列の束縛コピー。配列は値セマンティクスで、束縛
    // （代入・引数・戻り値・リテラルの要素・append の引数など）では
    // ディープコピーされる。typecheck が束縛地点で配列型の式をこの
    // ノードで包み、codegen が __rt_spell_copy_array で構造を複製
    // する。left_child が元の式、type がその式の型（深さの決定に使う）
    ND_COPY,
    // スカラーの min / max。`[引数...].min()`
    // への書き換えだと呼び出しごとに配列を確保するため、
    // 専用ノードにして codegen が一時スロット上で畳み込み、選択を
    // cmov で行う（割り当てなし）。typecheck の check_minmax が
    // ND_FUNCALL から書き換える。args が引数の並び（2個以上）、
    // array_len が引数の個数、offset が一時スロット2枠の先頭
    // （parse が min / max という名前の呼び出しに投機的に確保）、
    // val が 1 なら min・0 なら max、type が要素型、func が要素型
    // （クラス型のとき）の解決済み `__lt__`（ネイティブ経路は NULL）
    ND_MINMAX,
    // int 同士の冪乗。typecheck の check_binop_rest が
    // ND_BINOP（OP_POW）の検証を終えた後に作り替える。left_child が
    // 底、right_child が指数。codegen が繰り返し二乗法のループを
    // その場に展開する（呼び出し・確保なし）
    ND_POW,
    // inf リテラル。式の位置の `INF` をパーサがこの
    // 種別に変換する（ND_BOOL と同じ流儀）。val が値
    // （+INF = SPELL_INF_VALUE。定数の畳み込みで -INF や有限値に
    // なることもある）。型は TY_INF
    ND_INFLIT,
    // inf 型の飽和二項演算。typecheck の
    // check_binop_rest が、片方でも TY_INF の算術（+ - * / %）を
    // 検証した後に ND_BINOP から作り替える。op.binop が演算子、
    // left_child / right_child が被演算子（int 側は ND_WIDEN で
    // 包んである）。codegen が飽和列とエラー形の検査を出す
    ND_SATOP,
    // int → inf の変換。typecheck が広げる方向の暗黙
    // 変換・明示変換の地点で int 型の式をこのノードで包む。
    // left_child が元の式、型は TY_INF。codegen は ±INF への
    // クランプを出す
    ND_WIDEN,
    // inf → int の明示変換。`int(x)` の形だけが作る。
    // 値は内部表現の数値そのまま（INF は SPELL_INF_VALUE として
    // int に入る）なので、codegen は子の評価だけを行う
    ND_TOINT,
    // キャッシュ付き区間和。`a.sum(l..r)` / `a.sum(l..=r)`
    // を型検査がこのノードへ書き換える。left_child がレシーバ
    // （[int] 配列）、args が下限式、right_child が上限式で、val が
    // 終端を含むかどうか（0 / 1）。引数が Range 値そのもの
    // （変数・戻り値等）の形では args が Range 式で val = 2 になり、
    // right_child は NULL。範囲の正規化はスライス `a[lo:hi]` と
    // 同じ規約（負数は末尾から、[0, 長さ] へ丸め、逆転は空）
    //   val=3: 区間和キャッシュの番兵化（型不明への逃避）。
    //          left_child=対象の式、aux_type=対象の構造の型。
    //          値は対象そのもの
    //   val=4: val=3 の借用アドレス形。left_child=場所、
    //          値はその場所のアドレス（rw 借用引数用）
    ND_RANGESUM,
    // float (f64) リテラル・二項演算・int->float 変換
    ND_FLOAT,
    ND_FLOP,
    ND_TOFLOAT,
    // value class の独立値コピー
    ND_VCOPY,
    // enum / match ノード
    ND_ENUM_MAKE,
    ND_ENUM_TAG,
    ND_ENUM_FIELD,
    ND_MATCH,
    // 未束縛プレースホルダ（`_` / `_1` .. `_6`、範囲外の `_0` / `_7` .. `_9`）。
    // パーサが式の形をそのまま残し、型検査が期待型 `TY_FUNC` 等の境界で
    // `ND_LAMBDA` へリフトする（val は 1..6、範囲外は 0 または 7..9）
    ND_PLACEHOLDER,
} NodeKind;

// ---- 値域証明のための affine 形式 ----
// 「定数 + Σ 係数×原子」の形の記号式。原子は int 変数の値
// （AFF_VAR）か配列変数の長さ（AFF_LEN）。ループ変数の値域・
// 配列の長さの事実・添え字式をこの形に直して比較することで、
// 添え字が許可範囲（-len..len-1）に収まるか、あるいは常に
// 範囲外になるかをコンパイル時に判定する。原子は正規化のため
// aff_atom_cmp の順で整列させ、係数 0 の原子は持たない
#define AFF_VAR 0
#define AFF_LEN 1
#define AFF_MAX_ATOMS 6
typedef struct {
    int kind;       // AFF_VAR / AFF_LEN
    bool global;    // グローバルか（false ならローカルで off が効く）
    int off;        // ローカルのスロットオフセット
    char* name;     // グローバルの名前（トークンの文字列を指す）
    int nlen;
} AffAtom;
typedef struct {
    long c;
    int n;
    AffAtom atoms[AFF_MAX_ATOMS];
    long coeff[AFF_MAX_ATOMS];
} AffForm;

// ラムダ生成地点で落とす可能性のある所有フラグ。複製か借用かは
// 後段のクロージャ解析で確定する
typedef struct GenClear GenClear;
struct GenClear {
    int flag_off;
    Capture* capture;
    GenClear* next;
};

// 関数のフレームに確保した所有フラグスロットの一覧
typedef struct GenFlagSlot GenFlagSlot;
struct GenFlagSlot {
    int offset;
    GenFlagSlot* next;
};

typedef struct Node Node;
// 個数形入力の各次元。名前解決とスロット確保はパーサで済ませる。
typedef struct InputDim {
    int count_offset;
    int iter_offset;
    int index_offset;
    int dec_iter_offset;
    int dec_index_offset;
    Node* placeholder;
} InputDim;
struct Node {
    NodeKind kind;
    // ファイル直下でグローバルを束縛する位置の印
    bool gvar_decl;
    Op op;
    Node* left_child;
    Node* right_child;
    long val;
    double fval;
    int offset;
    // 無名スロットへの代入で、値が一時値ならスロットが所有する（交換文が
    // 添え字の基底として退避した配列、print が出力まで保持する配列）。
    bool slot_owns_temp;
    Node* cond;
    Node* then;
    Node* els;
    Node* init;
    Node* inc;
    Node* body;
    Node* next;
    char* name;
    int len;
    Node* args;
    // ND_FUNCALL（print 呼び出し）のときだけ使う: 名前つき
    // 引数（`sep=式` / `end=式`）の列。各要素は parse が通常の代入式
    // として読んだ ND_ASSIGN で、左辺がオプション名、右辺が値。
    // 型検査が、組み込み print なら sep / end オプションとして
    // 解釈し、利用者定義の print（関数・クラス）がある場合は
    // 代入式の位置引数へ戻して従来どおり解釈する
    Node* named_args;
    Token* literal_tok; // ND_STRLIT のデコード済みバイト列
    bool constraint_debug;
    bool constraint_chain_link;
    bool constraint_index;
    InputDim* input_dims; // ND_INPUT_COUNT の次元別スロット
    // `in` から作った構築・__read__ 呼び出しの対象クラス。名前で
    // 引き直さず、このクラスで検査する
    Class* input_klass;
    // `in` から作ったフィールド代入。private でも書ける
    bool input_field;
    // 型の指定も期待型もなく int と決めた読み取り。float との混在を
    // 黙って整数で読まないために使う
    bool input_default_int;
    int array_len;
    // 文字列リテラルの共有レジストリの ID（1始まり。
    // 0 は対象外）。パース時に登録し、脱糖で ND_ARRAY と
    // str(...) 呼び出し（ND_FUNCALL）へ写す。
    // codegen は ID から静的な共有インスタンスを参照する
    int lit_id;
    // ND_MCALL: 純粋な int 式とリテラルだけからなる f-string の部品数。
    // アセンブリ生成で連結をまとめる。0 なら通常のメソッド呼び出し。
    int fstr_parts;
    // ND_FOR のときだけ使う: 借用モードの添え字スロットの
    // オフセット。parse の make_for_iter が反復子スロット（offset）と
    // 並べて確保する。借用モードにならない for では使われない
    int idx_offset;
    // ND_FOR のときだけ使う（書き戻しガード）: 反復対象が
    // フィールド/添え字の場所のとき、その動的部分（コンテナと
    // 添え字）を1回だけ評価して退避する一時スロット2枠の先頭
    // オフセット。parse の make_for_iter が idx_offset と並べて
    // 確保する（ND_OPASSIGN の一時置き場と同じ投機的確保）
    int place_offset;
    // ND_INDEX のときだけ使う: 構造上つねに許可範囲
    // （-len..len-1）内にあることが保証される添え字アクセスの印。
    // コンパイラ内部が合成したアクセス（安全添え字の値アクセス、
    // 借用・特殊化ループの要素アクセスと書き戻し等）と、型検査が
    // 定数添え字＋既知の長さで範囲内を証明して添え字を正規化済みの
    // 定数へ書き換えたアクセスにだけ立つ。codegen はこの印のある
    // 添え字には範囲確認も正規化も出さない。利用者が書いた添え字
    // そのものでは立たない（parse は立てず、calloc で 0 になる）
    bool idx_trusted;
    // 許可範囲は証明済みで、負の添え字の正規化だけが必要。
    bool idx_normalize_only;
    // 単項 + を 0 + x に脱糖したノード。文字の加算は二項 + のみ。
    bool unary_plus;
    // `a..b` / `a..=b` から脱糖された Range 構築呼び出し。
    bool range_sugar;
    // ND_WHILE のときだけ使う: build_range_loop が
    // 書き換えた範囲ループに、値域証明のためのメタデータを記録
    // する。rl_lo / rl_hi はソースの範囲式（カウンタ形では
    // lo = 0、hi = 個数式）を affine 形式に直したもので、証明の
    // 後段解析がループ変数の取りうる値の区間をここから作る。
    // 形式に直せない形（Range を変数経由で渡す等）では
    // rl_proof が立たず、証明の対象外になる
    bool rl_proof;
    bool rl_var_global;
    int rl_var_off;
    char* rl_var_name;
    int rl_var_nlen;
    AffForm rl_lo;
    AffForm rl_hi;
    bool rl_incl;
    bool rl_reverse;
    // カウンタ形（`v@個数`）は上昇方向が確定している
    bool rl_counter;
    // ND_WHILE のときだけ使う: 特殊化した範囲ループのループ変数は、ループに入る
    // 時点のスロット range_lo_off の値以上、range_hi_off の値以下
    // （range_hi_open なら未満）だけを取る。range_bind はループ変数への束縛の
    // 代入。LLVM の非負解析が使う（asm は読まない）
    Node* range_bind;
    int range_lo_off;
    int range_hi_off;
    bool range_hi_open;
    // User body of a specialized string scan, after the byte load and cursor increment.
    Node* proof_string_scan_body;
    // 計算量表示用。特殊化した for の反復対象を保持する内部スロット。
    // int は回数、Range は範囲オブジェクト、配列は捕捉した配列。
    int complexity_iter_off;
    int complexity_cursor_off;
    // `for s in mask.submasks` の反復だけ: mask を置く隠しスロット
    int complexity_submask_off;
    bool complexity_array_loop;
    bool complexity_live_length;
    // 計算量表示用: zip のループ。条件は添字と各反復対象の長さの比較の AND
    bool complexity_zip;
    // ND_MULTIASSIGN のときだけ使う: 束縛対象の古い値を退避する
    // 隠しスロット群の先頭オフセット。parse が一時スロット（offset）
    // の直後に値の個数だけ確保する。0 は未確保（退避しない）
    int save_offset;
    // ND_MULTIASSIGN から書き換えた ND_BLOCK のときだけ使う:
    // 束縛後に実行する解放代入（multi_free）の連鎖。本体の連鎖には
    // 入れない（ブロックの値は最後の束縛の値のまま保つため、
    // codegen が本体の生成後に続けて生成する）
    Node* drop_frees;
    // 書き込み先の書き換えで作った検査済みのノード。再検査しない
    bool place_done;
    // ND_BLOCK: Dict の配列要素を直接読む融合形。先頭の退避が元の Dict。
    bool dict_read_index;
    Type* type;
    Type* anno;
    // ND_RANGESUM の無効化形（val=3/4）だけが使う:
    // 番兵を打つ対象の構造を表す型（式自身の型が型不明のときは
    // 受け側の型が入る）
    Type* aux_type;
    Class* klass;
    Function* func;
    Token* tok;
    // ND_VCALL: 確定した環境不要の呼び出し先。
    Function* vcall_target;
    // LLVM バックエンドだけが使う印（llvm/closures.h）
    Function* devirt_target;
    bool closure_on_stack;
    // 呼び出しの引数のラムダで、呼び出し後に捕捉の複製と環境を解放する
    bool closure_release;
    // ND_LAMBDA のときだけ使う: このラムダの捕捉一覧
    Capture* captures;
    // ND_FUNCALL のときだけ使う: 組み込みプリミティブならその種類
    int builtin;
    // ND_FUNCALL（構築）のときだけ使う: Dict の一時キー
    // 射影で作る「ビュー構築」の印。0 でない場合、この構築はヒープ
    // でなくフレーム上の一時スロット領域に実体を作り、view_off は
    // フィールド0の置き場のオフセット（実体のアドレスは
    // rbp - view_off）。型検査が、キークラスの __init__ が自明な形
    // であることを検証した構築にだけ付ける。codegen は calloc の
    // 代わりにこの領域へフィールドを書き込む
    int view_off;
    // ND_TUPLE / ND_TCOPY およびインライン対象タプルを返す
    // 呼び出し（ND_FUNCALL / ND_MCALL / ND_VCALL / 0引数 ND_MEMBER）
    // で使う: インライン対象タプルの一時領域の先頭オフセット。
    // 型検査が現在の関数のフレームに成分ワード数だけ確保し、codegen は
    // そこへ成分を書いてアドレス（rbp - temp_offset）を返す。0 は未確保
    // で、その場合は従来のヒープレコード経路へ落とす
    int temp_offset;
    // ND_BLOCK のときだけ使う: 一時キー射影で作った
    // 読み取りブロックの印。射影前のキー構築ノード（引数は
    // フィールド退避代入へ移し済み）を指す。`__getitem__` の書き戻し・
    // 矢印代入・値として先に検査された複合代入が `__getitem__`
    // 呼び出しの形を必要としたとき、この控えから通常の呼び出しへ
    // 組み直す（dict_proj_undo）。射影でないブロックでは NULL
    Node* proj_key;
    // 構築時の明示的な型引数。`名前<型, ...>(引数...)` の
    // 形で書かれた場合だけ parse が詰める。ctor_targ_count == 0 は
    // 指定なし（推論・期待型・既定に委ねる）。呼び出しなしで式の位置に
    // `名前<型, ...>` と書く形は無い
    Type* ctor_targs[MAX_TPARAMS];
    int ctor_targ_count;
    // ND_FUNCREF のときだけ使う: オーバーロードされた名前の
    // 関数参照で、期待型が無く解決を保留した印。保留したまま検査が
    // 終わらないよう、保留した呼び出し側が勝者を決めた後に再検査し、
    // 残っていれば曖昧エラーにする
    bool funcref_deferred;
    // 型を引数に渡す構築。`Deque(int)` のように構築の引数が
    // 型1つだけの場合に parse が立てる。要素型は ctor_targs[0] に入り、
    // 引数そのものは作らない（nargs は 0）。typecheck が要素型の
    // ゼロ値ファクトリを合成して引数へ差し込む
    bool ctor_type_arg;
    // ND_ASSIGN のときだけ使う: コンパイラ内部が対象の
    // コンテナを一時スロットへ退避するために作る代入の印。この代入は
    // 値の束縛ではなく場所の借用なので、束縛コピー（ND_COPY 化）の
    // 対象から外す。利用者の書いた代入では立たない（parse は立てず、
    // create_node の calloc で 0 になる）
    bool no_bind_copy;
    // このノードが表す値の受け渡し種別。ND_COPY /
    // ND_TCOPY / ND_TBOX では TRANSFER_INDEPENDENT_COPY、本物の束縛代入では
    // 束縛時の判定（複製・所有移転・ビット複写）、借用アドレスや
    // 場所退避では TRANSFER_BORROW。未分類の合成ノードでは
    // TRANSFER_UNSPECIFIED のまま
    int transfer_kind;
    // ND_ASSIGN のときだけ使う: check_assign を通った
    // 「本物の束縛」である印。コンパイラが合成した代入（一時スロット
    // への退避、借用モードの要素束縛など）は立たない。Drop の後段解析
    // はこの印のある代入だけを付け替えドロップの候補にする
    bool bind_real;
    // ND_ASSIGN のときだけ使う: 格納の直前に、対象が
    // 現在持っている値（変数ならスロットの値、添え字なら上書きされる
    // 要素）を深さ drop_depth で解放する印。後段解析が「対象の変数が
    // 汚染されておらず、値がそのスロットの所有である」と証明できた
    // 代入にだけ付ける
    bool drop_old;
    int drop_depth;
    // ND_ASSIGN のときだけ使う: 付け替えドロップ対象が
    // temp_offset==0 フォールバック由来の boundary_box（型不明スロット）である印。
    // codegen は配列解放ではなく直接 free を呼ぶ
    bool drop_box;
    // ND_ASSIGN のときだけ使う（複合代入の退避）: 対象の
    // 基底・添え字が一時スロットへの代入として対象ノードの子に
    // 埋め込まれ、右辺の読み取りがそのスロット読みで組み直されて
    // いる印。この形では退避代入は対象のアドレス計算の中で走る
    // ため、コード生成は右辺より先にアドレスを計算する旧順序を
    // 保つ（右辺を先に評価するとスロットが未初期化のまま読まれる）
    bool opassign_hoisted;
    // ND_ASSIGN のときだけ使う: desugar が複合代入・
    // ++/--（ND_OPASSIGN）から作った代入である印。複合代入の対象は
    // 読まれる側でもあるため、この代入だけでは対象が定義された
    // ことにならない（定義収集で対象を拾わない。拾うと
    // 未定義変数への複合代入が検査をすり抜けてしまう）
    bool from_opassign;
    // 複合代入・++/-- が文の位置にあり、式の値が捨てられる印（desugar が付ける）
    bool value_discarded;
    // 複合代入の値が使われうる印。`__setitem__` は値を返さないため、
    // 型検査は代入後の値を式の値にする形へ組み替える
    bool opassign_value;
    // 配列の `x += y` を末尾への追記にする印（コード生成は __add__ を呼ばない）。
    // iadd_candidate は右辺が x を書き換えないこと（effect.c）、iadd_inplace は
    // x の古いブロックを指す別名が無いこと（drop.c）を確かめた印。iadd_free_old は
    // 成長時に古いブロックを解放してよい
    bool iadd_candidate;
    // 追記にする `+=` の代入と、その呼ばれない `__add__`
    bool iadd_inplace;
    bool iadd_free_old;
    // 借用ループ変数への `+=` で、書き戻しの複製が要らないもの。反復対象の根（loops.c）
    Node* iadd_source;
    // ND_ASSIGN のときだけ使う（opassign_hoisted の形）: 格納先を
    // 右辺評価の後に再解決するための読み木。対象の場所（変数・
    // メンバー・添え字の連鎖）を、退避済みの添え字スロット読みで
    // 辿り直す形に組み直したもので、コード生成はアドレス計算を
    // この木でもう一度行い、現在の基底ポインタから格納先を求める。
    // 右辺が対象コンテナを伸長・付け替えしても、更新が現在の
    // 配列へ届くようにするため（基底の退避値のままだと、更新が
    // 旧ブロックへ行って黙って失われる）
    Node* reresolve;
    // chmin/chmax のブロックが条件成立時に書き込む場所。
    Node* extreme_store;
    // 借用ループ変数を付け替えうる文にだけ付く、直後に実行する書き戻し文の連鎖
    Node* loop_wb;
    // ND_ASSIGN のときだけ使う: 入力修飾子 `-`（`>> a-`）
    // の読み取り代入である印。対象の型が int でなければ型検査で
    // エラーにする（inf への広げ込みで素通りする形を弾くため、
    // 展開先の `-= 1` の検査だけには頼らない）。利用者の書いた
    // 代入では立たない（parse は立てず、calloc で 0 になる）
    bool input_minus;
    // 入力で新しく作ったローカル。後方のグローバルとの衝突検査に使う。
    bool input_decl;
    // `>>a[n]` の展開のうち、配列を作る代入と各要素を読む（減算する）代入。
    // 計算量の推定は、要素の上限を読み取った値の上限として扱う
    bool input_fill;
    // ND_APPEND のときだけ使う: check_append を通った
    // 本物の append である印（append_checked）と、成長時に古い
    // バッキングブロックだけを解放してよいか（append_free_old。
    // 後段解析が対象の根の変数の無汚染を証明できた場合に立てる。
    // 内包表記の蓄積スロットは最初から所有が閉じているため、
    // check_comprehension が直接 append_free_old を立てる）
    bool append_checked;
    bool append_free_old;
    // 借用ループの本体の中など、解放を禁じる文脈からこのノードが
    // 辿られた。借用モードの書き換えでは本体が複数の
    // 経路から辿られるため、注釈は訪問順に依存しないよう、禁止が
    // 一度でも付いたら解放フラグを付けない・消す
    bool drop_veto;
    // 複数代入の対象への束縛である印。複数代入の一時
    // スロットは対象の現在の値をコピーせず別名で持ち（コピーは
    // 束縛時に作られる）、付け替えドロップをすると、まだ消費されて
    // いない一時スロットが解放済みブロックを指してしまう。そのため
    // 複数代入の束縛そのものではドロップしない。古い値の解放は、
    // 束縛前に隠しスロットへ退避し束縛後に解放する形で別に行う
    // （multi_free の印の合成代入が担う）
    bool multi_bind;
    // ND_ASSIGN のときだけ使う: 複数代入の束縛後に、隠しスロットへ
    // 退避した束縛対象の古い値を解放するための合成代入（隠し
    // スロット = 0）の印。解放の可否は後段解析が、元の束縛対象
    // （mf_off / mf_global / mf_name / mf_len で示す変数）に対する
    // 通常の付け替えドロップと同じ条件（無汚染・借用ループのピン
    // でないこと）で判定し、認めた場合にだけ drop_old を立てる。
    // drop_depth は合成時に元の対象の型から設定済み
    bool multi_free;
    int mf_off;
    bool mf_global;
    char* mf_name;
    int mf_len;
    // ND_BLOCK のときだけ使う: check_multiassign が
    // 書き換えた複数代入ブロックである印。後段解析はこのブロックの
    // 束縛について、コピーでなく所有の移転（ムーブ）にできるものを
    // 判定する（annot_multiassign）
    bool multi_assign;
    // 複数代入の右辺を格納前に所有値として確保する。
    bool multi_snapshot;
    // ND_BLOCK のときだけ使う: check_comprehension が
    // 書き換えた内包表記のブロックである印。ブロックの値は蓄積
    // スロットに作られた新しい配列で、末尾の読み取りはムーブ
    // （move_read。読み取り直後にスロットを 0 にする）。後段解析は
    // このブロックを配列リテラルと同じ「フレッシュな生成子」と
    // して扱い、束縛コピーで包まない（所有は受け手へ移る）
    bool comp_block;
    // An owned array result must start with the exact capacity of a copy.
    bool fit_array_capacity;
    // ND_CONDITIONAL with total, side-effect-free arms. In a fused
    // reduction, evaluate both arms and select without a data-dependent branch.
    bool eager_select;
    // 結果スロットの所有を受け手へ渡す書き換えブロック
    bool owned_result_block;
    bool result_unused; // 文として置かれ、値が捨てられる呼び出し
    // 利用者が書いた式文の先頭と末尾のトークン。言語サーバーが
    // 使われない返り値の警告に使う
    Token* stmt_first;
    Token* stmt_last;
    // ND_MCALL のときだけ使う: 受け手が所有一時値なので、戻り値の
    // 無い func で受け手をその場で書き換え、受け手そのものを値にする
    // （`f().sorted` を複製なしの整列にする）。後段解析が付ける
    bool own_recv;
    // ND_MCALL のときだけ使う: 呼び出し中に受け手の実体が解放されうるので、
    // 抜けるまで解放を延ばす（effect.c が付ける）
    bool pin_receiver;
    // Range analysis metadata survives comprehension reduction fusion.
    bool proof_comp_expr;
    bool proof_comp_iter;
    bool proof_comp_unfiltered;
    // Positive constant upper endpoint of a standard array prefix slice.
    long slice_prefix;
    // ND_FUNCALL のときだけ使う: 組み込み `debug()` の
    // 呼び出しである印。型検査が付け、submit モードでは codegen が
    // 引数の評価ごと生成を省略する（debug モードでは `__eprintln`
    // への書き換えが済んでいるため、この印は submit でのみ残る）
    bool debug_call;
    // debug() の各引数のソーステキスト（ラベル表示用）
    char* debug_label;
    int debug_label_len;
    // ND_ASSIGN のときだけ使う: 複数代入で束縛対象の古い値を隠し
    // スロットへ退避する合成代入の印（ポインタの退避のみで、
    // コピーはしない）
    bool multi_save;
    // ND_ASSIGN のときだけ使う: 複数代入の束縛が所有の移転（ムーブ）
    // である印。後段解析が付け、codegen は束縛コピーをせず、格納後に
    // 移転元のスロット（右辺の読み取りスロット）を 0 にする
    bool multi_move;
    // ND_RETURN のときだけ使う: 戻り値が素のローカル
    // 変数の所有移転（コピー省略）のとき、その変数の
    // スロットのオフセット。終了時ドロップが戻り値を解放しないよう、
    // codegen はドロップの前にこのスロットを 0 にする。0 は無し
    int ret_move_offset;
    // 捕捉した反復対象の根（ローカル／グローバルの参照ノード）。
    // ND_WHILE では本体、ND_BLOCK では捕捉も含む文列で解放を防ぐ。
    Node* loop_pins;
    // ND_BLOCK に下ろした配列反復。直前の TRANSFER_BORROW の
    // 捕捉代入を、書き込み解析で必要なら独立コピーへ切り替える。
    Node* iteration_loop;
    Node* proof_array_source;
    // `>> g[h][w]` の読み取りループ（外側）。終わると g の全行は
    // 長さ max(0, 列数) になる。列数を持つ隠し変数の位置を input_rect_cols に持つ
    Node* input_rect_target;
    int input_rect_cols;
    int proof_enum_counter; // hidden ordinal in a lowered array .enum loop
    bool proof_safe_capture; // synthesized assignment in a safe-index guard
    // ブロックスコープ: このノードが根である部分木の
    // スコープで作られた名前付き変数。パースが付け（scope_vars）、
    // 型検査が配列型のものだけ候補にし（scope_cands）、後段解析が
    // 解放できるものだけを確定する（scope_drops）。codegen は
    // scope_drops を、その部分木の生成を包む解放として出す
    struct ScopeVar* scope_vars;
    struct DropVar* scope_cands;
    struct DropVar* scope_drops;
    // ND_LVAR / ND_GVAR の読み取りのときだけ使う:
    // last-use ムーブの引数読み取り。codegen は値を読んだ直後に
    // そのスロット（またはグローバル）を 0 にする
    bool move_read;
    // クラスインスタンスの生成管理: この読み取りが保持
    // 変数の生成をエスケープさせる位置にある印。codegen は値を
    // 読んだ直後に、保持変数の所有フラグ（フレームスロット
    // gen_clear_off）を 0 にする。ND_UNARY（OP_ADDR）のときも同じ
    // 意味で使う（派生参照を含むアドレス取得はエスケープ事象）。
    // 0 は対象外
    int gen_clear_off;
    // ND_LAMBDA のときだけ使う: 捕捉でエスケープする
    // 保持変数の所有フラグの一覧。codegen は環境を組み立てた直後に
    // 全て 0 にする
    GenClear* gen_clears;
    // ND_ASSIGN のときだけ使う: 対象が保持変数への束縛で、
    // 格納の直前に現在の生成を解放する印（付け替えドロップの
    // インスタンス版）。gen_flag_off は対象の所有フラグのフレーム
    // オフセット（0 はフラグ無し＝無条件解放）。gen_arm は格納後に
    // フラグへ書く値（1 = 新しい生成を所有、2 = 所有しない。
    // 0 はフラグを書かない＝フラグ無しの保持変数）
    bool gen_old;
    int gen_arm;
    int gen_flag_off;
    // ND_UNARY（OP_ADDR）のときだけ使う: 書き換え借用
    // 引数へ渡すために型検査が合成したアドレス取りである印。
    // 利用者の `&` と違い、被呼び出し側の借用規律で逃げないことが
    // 保証されるため、後段解析の汚染判定では借用として扱う
    bool borrow_addr;
    // 借りて取ったアドレスの先へ、後で書き込む印（交換と __at__ の戻り値）
    bool addr_written;
    // ND_BREAK / ND_CONTINUE のときだけ使う: 何段外の
    // ループが対象か（1 = 最も内側のループ）。0 は未設定で、読む側は
    // 1 として扱う（コンパイラ内部が合成した break / continue は
    // 常に深さ1）
    int exit_depth;
    // ND_BLOCK のときだけ使う: ループの書き戻しラップ
    // （wrap_loop_exits 系）が break / continue を包んで作った
    // ブロックである印。内側のループのラップが、自分の書き戻しを
    // このブロックの先頭へ差し込むために使う（書き戻しは内側から
    // 順に実行されなければならないため）
    bool exit_wrap;
    // ND_FOR / ND_COMPREHENSION のときだけ使う: ループ
    // 分解（`idx, val @ upd:` 等）で parse が合成した分解代入文
    // （ND_MULTIASSIGN。対象はループスコープの新規ローカルの木、
    // 値は隠し要素変数 left_child の読み）。ND_FOR では本体の先頭
    // にも差し込んであり、型検査は `.enum` の場合にこの文を
    // 「添字と要素」への束縛へ書き換える。ND_COMPREHENSION では
    // 本体に相当する場所が無いため、型検査が要素式の検査前に
    // この文を検査して葉の型を記録し、生成するループ本体の
    // 先頭へ差し込む。分解でないループでは NULL
    Node* unpack_stmt;
    // ND_MULTIASSIGN（と検査後に書き換わった ND_BLOCK）のときだけ
    // 使う: ループ分解のために parse が合成した分解
    // 代入である印。葉の束縛は単独ループ変数の借用と同じく
    // コピーせず要素の成分をそのまま借り、古い葉の値の退避・
    // 解放もしない（通常の分解代入の値コピー意味論とは別）
    bool loop_unpack;
};

// 後の評価で格納先が動きうるかの判定（typecheck/place.c）
bool expr_may_call(const Node* n);
bool place_can_move(const Node* n);

// Drop の対象スロット。offset はフレームスロットの
// オフセット、type はそのスロットの静的な型（解放の深さの決定に使う）。
// flag_off はクラスインスタンスの生成管理で使う:
// 0 でない場合、そのオフセットのフレームスロットが所有フラグで、
// 解放はフラグが立っている場合だけ行う（解放時にフラグも 0 にする）。
// 配列のエントリでは常に 0（静的に所有が確定している）
typedef struct DropVar DropVar;
struct DropVar {
    int offset;
    Type* type;
    int flag_off;
    DropVar* next;
};


// ブロックで作られた名前付き変数の記録。パースが
// ブロック（分岐の本体・素のブロック）の解析を終えた時点で、その
// ブロックで登録された変数を部分木の根ノードの scope_vars へ
// 付ける。型検査はこれを候補（scope_cands）に変え、後段解析が
// 解放可否を確定して scope_drops へ残す
typedef struct ScopeVar ScopeVar;
struct ScopeVar {
    char* name;
    int len;
    int offset;
    ScopeVar* next;
};

// 借用引数: Function.param_borrow の値。正規形は
// 引数名の前置 `ro`（読み取り専用）/ `rw`（書き換え可能）で、
// 記号形は `$` / `&`。対象は配列型の引数だけ
enum {
    BORROW_NONE = 0,
    BORROW_RO = 1,
    BORROW_RW = 2,
};

// インラインタプル用ローカル格納（引数にも使う）。
// 元の1ワードスロットは成分が連続して並ぶ拡張領域へのアドレスを持ち、
// 拡張領域そのものはフレーム内の別オフセットに置く。インライン対象の
// タプル引数も同じ構造で、プロローグで呼び出し側の領域から成分ワードを
// 写し取る（ヒープ箱詰めしない）
typedef struct InlineLocal InlineLocal;
struct InlineLocal {
    int slot_offset;
    int storage_offset;
    Type* type;
    InlineLocal* next;
};

// フレームスロット番号を添字にした印の集合。mark_slot で必要に応じて伸びる
typedef struct {
    unsigned char* bits;
    int len;
} SlotSet;

struct Function {
    Function* next;
    Function* name_next; // 名前索引の同じバケツの次の定義
    char* name;
    int len;
    Node* body;
    int nparams;
    int stack_size;
    // 借用引数: 引数ごとの借用の種別（BORROW_*）。
    // 型シグネチャには含めない（呼び出し側に印が無いため解決には
    // 使えない。ro / rw だけが違う定義は重複定義になる）
    int param_borrow[MAX_PARAMS];
    // 呼び出し元の場所が排他的に所有し、付け替え時に解放できる rw 引数。
    uint64_t rw_exclusive;
    // ASM のみ。証明済みの通常配列引数から入口コピーと所有を除く。
    uint64_t implicit_ro_params;
    // 型検査が使う一時スロットの次のオフセット。
    // 本体検査の開始時に stack_size の次のスロットへ初期化され、借用引数の
    // 実体化などで使う。検査の後段（hoist）は stack_size の
    // 後ろから取るため、ここで使った分は stack_size を伸ばして
    // おく
    int tc_temp_next;
    // インラインタプル用ローカル格納の一覧。本体検査の
    // 終わりで local_types から集め、拡張領域をフレームへ確保する
    InlineLocal* inline_locals;
    // Drop: drop_cands は本体の検査終了時点で集めた
    // 「配列型の名前付きローカルと引数」の候補一覧。drop_vars は
    // 後段解析が汚染判定を経て確定した、関数終了時に解放する一覧
    DropVar* drop_cands;
    DropVar* drop_vars;
    // アドレス引数が関数の外へ逃げるか（エスケープ要約）。
    // 呼び出し側の汚染判定が使う。後段解析が固定点で求める
    // ESCAPE_NO / ESCAPE_RETURN（戻り値としてだけ外へ出る） / ESCAPE_YES
    unsigned char param_escape[MAX_PARAMS];
    // 戻り値の所有が呼び出し側へ移転するか（returns_owned
    // 要約）。全ての return 経路が、構築か returns_owned 呼び出し
    // 由来の値を、その値が関数内のどこでもエスケープ事象を受けずに
    // 返す場合だけ真。呼び出し側は戻り値を「生成」として扱える。
    // 後段解析が param_escape の確定後に固定点で求める
    bool ret_owned;
    // 戻り型未確定（TY_UNKNOWN）の関数が、全経路で
    // temp_offset==0 フォールバック由来の新鮮な boundary_box を返すときの
    // 元タプル型。呼び出し側は戻り値を所有箱として解放できる
    Type* ret_boundary_box;
    // この関数のフレームにある所有フラグスロットの
    // オフセット一覧。プロローグで全て 0 に初期化する
    struct GenFlagSlot* gen_flags;
    Token* param_tokens[MAX_PARAMS];
    Type* param_types[MAX_PARAMS];
    Type* return_type;
    Class* klass;
    // ラムダのときだけ使う
    bool is_lambda;
    // トップレベル文をまとめた関数（`TESTCASE` 本体を含む）。
    // グローバルを `rw` なしで書き換えられる
    bool is_script;
    RwName* rw_globals;
    // 内側の関数が `rw` で借りるローカルのスロットと、書き換えられない
    // 配列の要素を借りているループ変数のスロット（添字はスロット番号）
    SlotSet rw_borrowed;
    SlotSet frozen_slots;
    // 式本体ラムダ（`=> 式`・旧 `-> 式`・プレースホルダ）の印。
    // 本体式が void 呼び出しなら void ラムダになり、`-> void` の
    // ときは非 void 式をエラーにする
    bool lambda_expr_body;
    // プレースホルダラムダの印（LSP の定義走査で括弧式を
    // 引数リストと誤認しないために使う）
    bool is_placeholder;
    // `=>` ラムダの印（LSP で `-> 戻り型` を旧矢印形本体と区別）
    // 数値文脈だけで int と既定した引数のビットマスク
    uint64_t param_int_defaulted;
    int env_offset;
    // ローカル def の自己参照用スロット（自己参照が無ければ 0）
    int local_def_self_offset;
    Capture* captures;
    // LLVM バックエンドだけが使う（llvm/closures.h）
    uint64_t llvm_stable_fn_params;
    int llvm_closure_index;
    bool llvm_unbox_seen;
    bool lambda_checked;
    Type* func_type;
    // 到達可能性: codegen が入口から辿って印を付ける。
    // 印の無い関数はアセンブリへ出さない
    bool reachable;
    // ジェネリクス実体化メソッドの遅延検査: 実体化された
    // メソッドは、検査済みの本体から呼び出されているもの（tc_wanted）
    // だけを typecheck が検査する。tc_done は検査済みの印
    bool tc_wanted;
    bool tc_done;
    bool tc_in_progress;
    // value class の自動生成メソッド（呼ばれたものだけ遅延検査する）
    bool is_auto_method;
    // prelude の読み込み中に定義された関数か。
    // parse.c が spell_loading_prelude を見て立てる。chr の定数
    // 範囲チェックを、名前でなく解決先で判定するために使う
    bool from_prelude;
    // prelude 側の関数が定義されたモジュールの表示名（`std/core.sp` など）。
    // 実行時エラーの位置表示に使う。利用者の関数は NULL
    const char* src_file;
    // 定義した名前のトークン。再定義エラーの位置と行番号に
    // 使う。合成された関数（ラムダ・入口・ゼロ値ファクトリ等）は
    // NULL のまま
    Token* name_tok;
    // `#[memo]`: parse が立てる印。typecheck が冒頭で
    // 本体関数（実装）とキャッシュを引くラッパーへ分解し、印は
    // そこで下ろす。ラッパーは通常の関数として検査される
    bool memo;
    // 注釈なし引数を持つ関数（テンプレート）を呼び出しの型ごとに
    // 実体化したものは、元の定義を指す。型検査の間、名前解決は
    // 実体を候補に数えない
    Function* instance_of;
    // 戻り型を推論する関数の、検査前の本体の控え（検査し直し用）
    Node* pristine_body;
    // 戻り型が未確定の呼び出し結果を使ったため、検査し直す印
    bool tc_retry;
    // 実体化の起点となった呼び出し（診断の併記用）
    Token* instance_tok;
    // `-> rw V` で宣言した `__at__`。`return 場所` はアドレスを返す
    bool returns_place;

    // `#[property]`: 括弧を省略して呼べる、値を変えないメソッド
    bool attr_property;
    // #[property] の検査が使う要約（property.c）
    unsigned prop_w0, prop_w1, prop_v;
    unsigned __int128 prop_ret;
    // クラス本体の `if`の条件。数値の型パラメータを
    // 当てはめて真になる実体にだけ、このメソッドを複製する
    Node* guard;
    // ジェネリック関数・メソッドの型パラメータと実体化情報
    char* tparams[MAX_TPARAMS];
    int tparam_lens[MAX_TPARAMS];
    int tparam_count;
    Function* fn_origin;
    Type* fn_targs[MAX_TPARAMS];
    int fn_targ_count;
    // 属性記法 `#[...]`（`@` 繰り返し糖衣とは分離）
    bool attr_inline;
    // `#[unchecked]`（標準ライブラリ専用）。添え字が範囲内と実装で保証できる
    // 関数。LLVM の提出モードは範囲検査と負添え字の補正を出さない
    bool attr_unchecked;
    char* attr_intrinsic;
    char* attr_doc;
    int attr_cfg_debug;
    // 属性 `#[lang("...")]` の値（prelude などの特別扱い識別用）
    char* lang_attr;
};

// AST 上の名前と、出力済みシンボルの名前は同じ規則で判定する
static inline bool name_is_main(const char* name, int len) {
    return len == 4 && !memcmp(name, "main", 4);
}

static inline bool function_is_main(const Function* fn) {
    return fn && !fn->klass && name_is_main(fn->name, fn->len);
}

typedef struct LVar LVar;
typedef struct SymChain SymChain;
struct LVar {
    char* name;
    int len;
    int offset;
    LVar* next;
    int array_len;
    // 名前索引（parse/symtab.c）が使う。同じ鎖で一つ古い同名の束縛と、
    // 鎖の根からの位置
    LVar* shadowed;
    SymChain* chain;
    int depth;
    bool hidden; // 内包表記の解析中だけ名前解決から隠す
    bool referenced;
    bool implicit_read; // 定義が見つかるまで読み取りに割り当てた仮のスロット
    // 仮のスロットを作ったトークンと、束縛前にもう一度その名前に
    // 解決されたトークン
    Token* implicit_tok;
    Token* early_tok;
    // グローバル: トップレベルの代入がこの名前を束縛した
    bool global_bound;
    bool keep_tuple_box;
    bool is_param;
    // `rw` を持つ関数値を束縛した変数。呼び出しにだけ使える
    bool restricted;
    // 本体を解析し終える前の自己参照で、呼び出しでなく値として使った位置
    Token* value_tok;
};

struct Field {
    Field* next;
    char* name;
    int len;
    Type* type;
    int offset;
    bool keep_tuple_box;
    bool is_private;
    // Function.guard と同じ。真になる実体だけがこのフィールドを持つ
    Node* guard;
};

typedef struct EnumVariant EnumVariant;
struct EnumVariant {
    char* name;
    int len;
    int tag;
    Type* payload_types[MAX_PARAMS];
    int npayload;
    EnumVariant* next;
};

struct Class {
    Class* next;
    char* name;
    int len;
    Field* fields;
    Type* type;
    char* tparams[MAX_TPARAMS];
    int tparam_lens[MAX_TPARAMS];
    int tparam_count;
    // 数値の型パラメータの印と、受け付ける値の範囲（両端を
    // 含む）。`<N: int>` は 0 以上のすべて、`<N: 2..=3>` は 2 と 3 だけ
    bool tparam_is_num[MAX_TPARAMS];
    long tparam_min[MAX_TPARAMS];
    long tparam_max[MAX_TPARAMS];
    Class* origin;
    Type* targs[MAX_TPARAMS];
    int targ_count;
    // クラス宣言を既に読んだか。program() の先行スキャンは
    // register_class で仮登録だけをするため、宣言済みかどうかは
    // class_decl がこの印で管理し、同名クラスの再定義を止める。
    // decl_tok は最初の宣言の名前トークン（行番号の併記用）
    bool declared;
    // prelude で宣言したクラス
    bool from_prelude;
    bool is_value;
    bool is_enum;
    EnumVariant* variants;
    Token* decl_tok;
    char* lang_attr;
    // LLVM バックエンドだけが使う: 実体がその場で書き換えられるので、
    // 値で持てない（llvm/unbox.h）
    bool llvm_mutated;
};

extern Token* token;
extern LVar* locals;
extern LVar* globals;

// TESTCASE / @@ のケースの終わりに解放・ゼロ化するグローバル。
// parse が、ケース本体で代入した名前のうち、どの関数からも使われず
// ローカルへ格下げされたものを除いて集め、memo の分解が足す。
// free_it は、drop 解析の終わりに「解放してよいか」を確定した結果
// （汚染・借用のグローバルは解放せずゼロ化だけ行う）
typedef struct CaseResetVar CaseResetVar;
struct CaseResetVar {
    char* name;
    int len;
    bool free_it;
    CaseResetVar* next;
};
extern CaseResetVar* case_reset_vars;
void case_reset_add(char* name, int len);
extern char* src;
extern char* src_name;

extern Class* parsing_klass;
extern Function* parsing_func;

extern Type ty_int;
extern Type ty_i32;
extern Type ty_u8;
extern Type ty_inf;
extern Type ty_float;
extern Type ty_char;
extern Type ty_array;
extern Type ty_unknown;
extern Type ty_void;

long token_start(Token* tok);
long token_end(Token* tok);
char* token_text(Token* tok);
char* token_found_text(Token* tok);
// 標準モジュールのパスから表示名（`std/core.sp`）を作る
const char* spell_module_display_name(const char* path);

void report_complexity(Function* prog);
void report_complexity_to(FILE* out, Function* prog, Function* only);
// プログラム全体の見積もり。summary に `全体: 最悪 O(...)` などの 1 行を書き、
// out には全体の行・目安と内訳を出す。入口が無ければ summary は変えない
void report_program_complexity_to(FILE* out, Function* prog, char* summary, size_t size);
// 注釈の無い引数を持ち、呼び出しの型ごとに実体化する定義そのもの
bool fn_is_template(const Function* fn);

Node* create_node(NodeKind kind);
Node* create_number_node(long num);
Class* find_class(char* name, int len);
Class* find_class_by_lang(const char* lang);
bool class_has_lang(const Class* klass, const char* lang);
bool func_has_lang(const Function* fn, const char* lang);
// 型 t の値が実際に持つフィールドの並びを引くクラス。数値の型引数で
// フィールドの有無が変わるクラスだけ、テンプレートでなく
// 実体を返す。型だけを取るクラスはどの実体も並びが同じなので、
// テンプレートのままにして解放ヘルパなどを実体間で共有する
Class* layout_class(Type* t);
// 型の別名。`type Pos2 = Pos<2>` が指す型を返す。別名で
// なければ NULL
Type* find_type_alias(char* name, int len);
// 数値の型引数が宣言の範囲に入っているかを検査する。tok は書かれた
// 位置で、実体化で初めて値が決まった場合は NULL
void check_num_targ(Class* klass, int index, long val, Token* tok);
Function* instantiate_func(Function* tmpl, Type* targs[], int targ_count);
// 数値の型パラメータの条件に使える二項演算子か
bool tparam_cond_op(BinOp op);
bool type_strict_equals(Type* a, Type* b);
char* type_text(Type* type);
typedef struct {
    const char* name;
    int nparams;
    Type* params[MAX_PARAMS];
    Type* ret;
    // C ABI。i = int64_t、w = int、p = ポインタ、d = double。
    const char* abi_params;
    char abi_ret;
} ExternInfo;
const ExternInfo* find_spell_extern(const char* name, int len);
// 登録済みの別名の名前トークンを順に返す（なければ NULL。LSP 用）
Token* type_alias_name_at(int index);
// 型 t を指す prelude の別名があれば、その名前を返す（表示用）
bool prelude_alias_name(Type* t, char** name, int* len);
Class* spell_all_classes(void);

Type* array_type(Type* elem);
Type* num_type(long val);
// Pos<N> なら次元 N を、Pos でなければ 0 を返す
int pos_dim(Type* type);
Type* func_type(Type* params[], int nparams, Type* ret);
Type* addr_type(Type* elem);
Type* tuple_type(Type* elems[], int count);

void error_input_shadow(Token* tok);
// ポインタをキーにする伸長可能なハッシュ表。0 初期化が空の表
typedef struct {
    const void* key;
    void* value;
} PtrPair;
typedef struct {
    PtrPair* pairs;
    size_t cap;
    size_t count;
} PtrMap;
void* ptr_map_get(const PtrMap* pm, const void* key); // 無ければ NULL
void ptr_map_put(PtrMap* pm, const void* key, void* value);
void ptr_map_free(PtrMap* pm);

typedef void (*AstVisitor)(Node* node, void* ctx);
// 構文の子リストを前順で辿る。関数への参照や解析の補助フィールドは辿らない
void ast_walk(Node* root, AstVisitor visit, void* ctx);
// 複数の子フィールドに同じノードがある場合も 1 回だけ訪れる
void ast_walk_once(Node* root, AstVisitor visit, void* ctx);

// 文字列（先頭とバイト数）をキーにする伸長可能なハッシュ表。0 初期化が空の表。
// key の指す先は表より長く生きること
typedef struct {
    const char* key;
    int len;
    void* value;
} StrPair;
typedef struct {
    StrPair* pairs;
    size_t cap;
    size_t count;
} StrMap;
void* str_map_get(const StrMap* sm, const char* key, int len); // 無ければ NULL
void str_map_put(StrMap* sm, const char* key, int len, void* value);
void str_map_free(StrMap* sm);

// fn(arg) を、深い再帰に耐える大きなスタックのスレッドで実行して戻るのを待つ
void spell_run_deep(void (*fn)(void*), void* arg);

// p から始まる UTF-8 の 1 文字のバイト数。正しい並びでなければ 1 を返す。
// 後続バイトが 10xxxxxx でない所で打ち切るので、終端の '\0' を越えて読まない
static inline int utf8_seq_len(const char* p) {
    const unsigned char* s = (const unsigned char*)p;
    unsigned char lo = 0x80, hi = 0xBF;
    int n;
    if (s[0] >= 0xC2 && s[0] <= 0xDF) {
        n = 2;
    } else if (s[0] >= 0xE0 && s[0] <= 0xEF) {
        n = 3;
        if (s[0] == 0xE0) lo = 0xA0; // 冗長な表現
        if (s[0] == 0xED) hi = 0x9F; // サロゲート
    } else if (s[0] >= 0xF0 && s[0] <= 0xF4) {
        n = 4;
        if (s[0] == 0xF0) lo = 0x90;
        if (s[0] == 0xF4) hi = 0x8F; // U+10FFFF より上
    } else {
        return 1;
    }
    if (s[1] < lo || s[1] > hi) return 1;
    for (int i = 2; i < n; i++) {
        if ((s[i] & 0xC0) != 0x80) return 1;
    }
    return n;
}

void error_at(long start, long end, char* fmt, ...);
void error_at_v(long start, long end, char* fmt, va_list ap);
void error_plain(char* fmt, ...);
void error_plain_v(char* fmt, va_list ap);
void error_internal(char* fmt, ...);

// エラーの回収（LSP サーバー用）。キャプチャ有効中のエラーは表示も
// exit もせず、下の診断リストへ記録される。記録したあとの振る舞いは
// 状況で変わる: parse 中は文単位のリカバリ先（error_capture_set_recover）
// へ longjmp し、typecheck 等で継続モード（error_capture_set_continue）
// の間は呼び出し側へ戻って検査を続け、それ以外（字句解析中や上限到達、
// 内部エラー）は error_capture_begin の jmp_buf へ longjmp して
// チェック全体を打ち切る。通常モードでは無効で、従来どおり表示して
// exit(1) する
#define ERROR_DIAG_MAX 50
// 診断の修正案（LSP の CodeAction 用）。src の [start, end) を text に置き換える
#define ERROR_FIX_MAX 2
typedef struct {
    char title[256];
    char text[256];
    long start;
    long end;
} ErrorFix;
typedef struct {
    char message[4096];
    long start;
    long end;
    bool has_pos;
    char* src;
    int nfixes;
    ErrorFix fixes[ERROR_FIX_MAX];
} ErrorDiag;
extern ErrorDiag error_diags[ERROR_DIAG_MAX];
extern int error_diag_count;
extern ErrorDiag warning_diags[ERROR_DIAG_MAX];
extern int warning_diag_count;
void warning_at(long start, long end, char* fmt, ...);
// 次に記録するエラー診断に修正案を付ける。キャプチャ無効（CLI）では何もしない
void error_fix_add(const char* title, long start, long end, const char* text);

jmp_buf* error_capture_begin(void);
void error_capture_end(void);
bool error_capture_enabled(void);
void error_capture_set_continue(bool enabled);
jmp_buf* error_capture_set_recover(jmp_buf* jb);

// コンパイルのパイプライン（main.c）。LSP サーバーからも使う
typedef struct ImportName ImportName;
struct ImportName {
    char* name;
    char* alias;
    ImportName* next;
};

typedef struct ImportDecl ImportDecl;
struct ImportDecl {
    char* module;
    bool is_star;
    ImportName* names;
    Token* tok;
    ImportDecl* next;
};

// p を含む、読み込んだ本文とそのファイル名（LSP の定義ジャンプ用）。無ければ NULL
const char* spell_source_of(const char* p, const char** text);
void spell_record_import(const char* module, bool is_star, ImportName* names, Token* tok);
void spell_reset_modules(void);
void spell_set_user_source_hint(const char* text);
char* spell_bundle_program(const char* path);
void spell_prescan_classes(Token* head_t);
Function* load_program(char* path);
Function* load_program_prelude(char* path);
Function* load_program_prelude_text(char* text, char* path);
// prelude として読み込み中かどうか。CompileContext.loading_prelude へ集約済み
#define spell_loading_prelude (ctx_current()->loading_prelude)
// debug モードかどうか。CompileContext.debug_mode へ集約済み
#define spell_debug_mode (ctx_current()->debug_mode)
// プログラム内に sum(範囲) の使用があるか。CompileContext.rangesum_used へ集約済み
#define spell_rangesum_used (ctx_current()->rangesum_used)
// prelude のソース名（表示用）。CompileContext.prelude_src_name へ集約済み
#define spell_prelude_src_name (ctx_current()->prelude_src_name)
Function* load_program_text(char* text, char* name);
Function* load_program_text_at(char* text, char* path);
void spell_prelude_path(char* buf, long size);
// LSP 用: import 名 module（"std.core" 等）のモジュールを、ファイルの代わりに text で読む
void spell_set_module_override(const char* module, char* text);
bool spell_module_override_used(void);

Token* tokenize(char* s);
// f-string のリテラル部分 [start, end) をデコードして malloc した
// バッファを返す。`\{` は `{`、`\}` は `}` になり、
// それ以外のエスケープは通常の文字列と同じ対応表で解釈する。
// first は f-string の `f` の位置、quote は引用符（エラー表示用）
char* decode_fstr_literal(char* start, char* end, int* out_len, char* first, char quote);
// リテラル1つ分（通常の文字列、または `f` の位置から始まる
// f-string）を読み飛ばし、閉じ引用符の直後を返す。
// 構造検査済みの前提で、字句解析と同じ境界で読み飛ばす
char* fstr_skip_literal(char* p);
Function* program();
// 文字列リテラルの共有レジストリ（parse.c が持つ）
int register_str_lit(char* bytes, int len);
int str_lit_total();
void str_lit_get(int id, char** bytes, int* len);
Function* ensure_entry_point(Function* prog);
// 代入の左辺が数値の型パラメータならエラーにする
void reject_tparam_target(Node* node);
void desugar(Function* prog);
Node* desugar_string(Node* node);
void typecheck(Function* prog);
Type* find_global_type(Node* node);
LVar* find_global_slot(const Node* node);
bool global_tuple_inline(Node* node);
Field* member_field(const Node* node);
bool field_tuple_inline(const Field* field);
bool capture_tuple_inline(const Capture* capture);
bool program_uses_main(Function* prog);
int copy_depth(Type* t);
Function* find_plain_function(Function* prog, const char* name, int len);
// 関数一覧の名前索引。型検査以降の名前引きが一覧全体を走査しないためのもの。
// 一覧へ足したら fn_index_add、一覧から外したら fn_index_build で作り直す。
// 同名の定義は一覧と同じ順に並ぶ（末尾以外への挿入は固有名の関数だけ）
void fn_index_build(Function* prog);
void fn_index_add(Function* fn);
Function* fn_index_bucket(const char* name, int len);
void codegen(Function* prog);
// 1 バイト str リテラルとの s[i] の比較を、バイト比較へ融合する（codegen.c）。
// init の後、融合できるノードなら添え字読みのノードと比較条件（x86 の setcc 名）を返す
void str_char_fusion_init(Function* prog, Node* prelude_body);
Node* str_char_compare_fusion(Node* node, unsigned char* byte, const char** setcc, Field** chars);

// LLVM IR 出力器（--backend=llvm）。ランタイムを連結した単一の .ll を out へ書く。
// source_text は元の spell ソースで、先頭に ; コメントとして残す
void codegen_llvm(Function* prog, FILE* out, const char* source_text);
// 元のソースを ; コメントのブロックにして書く（IR の先頭に置く）
void llvm_write_source_comment(FILE* out, const char* source_text);
// clang が印字した LLVM IR を、意味を変えずに短くして書く
void llvm_shrink_ir(const char* ir, size_t len, FILE* out);
char* peephole_asm(char* src);
char* asm_shorten_labels(char* src);
char* asm_add_indent(char* src);
