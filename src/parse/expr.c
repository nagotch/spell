#include "spell.h"
#include "parse_internal.h"

static Node* array_literal();
static bool ctor_typeargs_ahead(Token* ident);
static bool typearg_ctor_ahead(Token* ident);
static Token* scan_type(Token* t);
static void expect_type_end();
static bool input_type_ahead(void);
static Type* parse_type_arg(Class* klass, int index);
static bool token_ends_value(Token* t);

// 「(引数, ...)」の中身を読む。開き括弧は消費済み。引数なしなら NULL
static bool suppress_multi = false;

// 入力対象（`>> _`）の解析中は真。対象の `_` は破棄先の変数で
// あってプレースホルダではないため、ラムダ化を止める
static bool suppress_placeholder = false;

// for の頭の式（反復対象・回数）と if / while の条件を読んでいる
// 間は真。その位置では式の直後の `:` が suite の区切りと競合する
// ため、型注釈の `:` は「型 = 」と続く場合だけ注釈として扱う
// （annotation_ahead）
bool suppress_anno = false;

int expr_depth = 0;
int comp_filter_depth = -1;
static Token* conditional_bar;

// `=>:` スイート本体ラムダを許可する文脈
int suite_lambda_ctx = SUITE_CTX_NONE;

// if / elif / while / for / match の頭の式を読んでいる間は真。その中の
// 呼び出し引数には `=>:` のスイート本体を書けない（本体と、頭に続く
// ブロックが同じ段に並んで読みにくいため）
bool in_header_expr = false;

// 式の読み取りで使う文脈（括弧の深さ・各種の抑制フラグ）の保存・復元。
// 呼び出し引数の中の `=>:` の本体は、括弧の中にありながら文の並び
// （改行で文が終わる世界）なので、本体を読む間は文の先頭と同じ
// 状態にし、読み終えたら外側の式の状態へ戻す。static 変数は外へ
// 公開せず、ここだけで扱う
void expr_ctx_save(ExprCtx* saved) {
    saved->depth = expr_depth;
    saved->comp_filter_depth = comp_filter_depth;
    saved->multi = suppress_multi;
    saved->anno = suppress_anno;
    saved->placeholder = suppress_placeholder;
    saved->bar = conditional_bar;
    saved->suite = suite_lambda_ctx;
    saved->header = in_header_expr;
}

void expr_ctx_enter_stmt(ExprCtx* saved) {
    expr_ctx_save(saved);
    expr_depth = 0;
    comp_filter_depth = -1;
    suppress_multi = false;
    suppress_anno = false;
    suppress_placeholder = false;
    conditional_bar = NULL;
    suite_lambda_ctx = SUITE_CTX_NONE;
    in_header_expr = false;
}

void expr_ctx_restore(const ExprCtx* saved) {
    expr_depth = saved->depth;
    comp_filter_depth = saved->comp_filter_depth;
    suppress_multi = saved->multi;
    suppress_anno = saved->anno;
    suppress_placeholder = saved->placeholder;
    conditional_bar = saved->bar;
    suite_lambda_ctx = saved->suite;
    in_header_expr = saved->header;
}

// 深さ0で、次のトークンが前のトークンより後の行にあれば、式はそこで
// 終わり（文の終わりは改行でもよい）。演算子の後など、式が
// 未完の位置ではこの判定を使わないため、被演算子は次の行に置ける
static bool at_expr_line_break() {
    return expr_depth == 0 && token->prev && token->line > token->prev->line;
}

static Node* parse_args() {
    expr_depth++;
    int saved_suite = suite_lambda_ctx;
    suite_lambda_ctx = SUITE_CTX_CALL_ARG;
    Node* result;
    if (consume(")")) {
        result = NULL;
    } else {
        Node head;
        head.next = NULL;
        Node* cur = &head;
        bool saved = suppress_multi;
        suppress_multi = true;
        do {
            cur->next = expr();
            cur = cur->next;
        } while (consume(","));
        suppress_multi = saved;
        expect(")");
        result = head.next;
    }
    suite_lambda_ctx = saved_suite;
    expr_depth--;
    return result;
}

// print 呼び出し専用の引数リスト。位置引数の後に
// `名前=式` の名前つき引数（sep / end）を書ける。名前つき引数の
// 形（識別子の直後に単独の `=` が続く並び）は通常の代入式として
// 読み、ND_ASSIGN のまま node->named_args へ繋ぐ。解釈は型検査が
// 行う: 組み込み print では sep / end オプション、利用者定義の
// print では代入式の位置引数へ戻す。名前つき引数の後に位置引数が
// 続く形は、parse の段階では組み込み print か判別できないため
// エラーにせず、並び順を保ったまま名前つき引数の列へ繋ぐ
// （組み込み print では型検査がエラーにする。利用者定義の print
// では全て位置引数として従来どおり読める）
static Node* parse_print_args(Node* node) {
    expr_depth++;
    int saved_suite = suite_lambda_ctx;
    suite_lambda_ctx = SUITE_CTX_CALL_ARG;
    Node* result;
    if (consume(")")) {
        result = NULL;
    } else {
        Node head;
        head.next = NULL;
        Node* cur = &head;
        Node nhead;
        nhead.next = NULL;
        Node* ncur = &nhead;
        bool seen_named = false;
        bool saved = suppress_multi;
        suppress_multi = true;
        do {
            if (token->kind == TK_IDENT && token->next
                    && token->next->kind == TK_SYMBOL && token->next->len == 1
                    && token->next->str[0] == '=') {
                seen_named = true;
                ncur->next = expr();
                ncur = ncur->next;
            } else if (seen_named) {
                ncur->next = expr();
                ncur = ncur->next;
            } else {
                cur->next = expr();
                cur = cur->next;
            }
        } while (consume(","));
        suppress_multi = saved;
        expect(")");
        result = head.next;
        node->named_args = nhead.next;
    }
    suite_lambda_ctx = saved_suite;
    expr_depth--;
    return result;
}

// debug() 呼び出し専用の引数リスト。各引数のソース上の範囲を
// debug_label / debug_label_len に控えて、`変数 = 値` 形式で出す
static Node* parse_debug_args(void) {
    expr_depth++;
    int saved_suite = suite_lambda_ctx;
    suite_lambda_ctx = SUITE_CTX_CALL_ARG;
    Node* result;
    if (consume(")")) {
        result = NULL;
    } else {
        Node head;
        head.next = NULL;
        Node* cur = &head;
        bool saved = suppress_multi;
        suppress_multi = true;
        do {
            Token* start_tok = token;
            Node* arg = expr();
            Token* end_tok = token->prev;
            if (start_tok && end_tok && start_tok->str) {
                long start_pos = token_start(start_tok);
                long end_pos = token_end(end_tok);
                if (end_pos > start_pos) {
                    arg->debug_label = start_tok->str;
                    arg->debug_label_len = (int)(end_pos - start_pos);
                }
            }
            cur->next = arg;
            cur = cur->next;
        } while (consume(","));
        suppress_multi = saved;
        expect(")");
        result = head.next;
    }
    suite_lambda_ctx = saved_suite;
    expr_depth--;
    return result;
}

// `>>` 文の代入対象を1つ読む。対象の解析中はカンマ区切りの複数代入
// （a, b = ...）と誤認しないよう suppress_multi を立てる。対象の形は
// 単独形の `>>` と同じ（識別子・添字・メンバー）で、束縛まで行う
Node* parse_input_target() {
    // 裸の名前（括弧で囲んだ名前も含む）は、読み取りや捕捉をせず宣言する。
    Token* name = token;
    int parens = 0;
    while (name->kind == TK_SYMBOL && name->len == 1 && name->str[0] == '(') {
        name = name->next;
        parens++;
    }
    if (name->kind == TK_IDENT) {
        Token* after = name->next;
        while (parens && after->kind == TK_SYMBOL && after->len == 1 && after->str[0] == ')') {
            after = after->next;
            parens--;
        }
        if (!parens && (after->line > after->prev->line || after->kind != TK_SYMBOL
                || (after->len == 1 && strchr(",;}", after->str[0]))
                || (after->len == 2 && !memcmp(after->str, "::", 2)))) {
            token = after;
            return declare_input_var(name);
        }
    }

    bool saved = suppress_multi;
    bool saved_placeholder = suppress_placeholder;
    int saved_suite = suite_lambda_ctx;
    suppress_multi = true;
    suppress_placeholder = true;
    suite_lambda_ctx = SUITE_CTX_NONE;
    Node* target = expr();
    suppress_multi = saved;
    suppress_placeholder = saved_placeholder;
    suite_lambda_ctx = saved_suite;
    if (target->tok && (target->kind == ND_LVAR || target->kind == ND_GVAR
            || target->kind == ND_CAPVAR || target->kind == ND_FUNCREF)) {
        return declare_input_var(target->tok);
    }
    return target;
}

// 入力文の対象が「個数形」（未束縛の識別子＋`[式]`）かどうかを、現在の
// トークン位置から判定する（消費はしない）。基底名が束縛済みなら従来の
// 添字形（既存配列の1要素への読み取り）になる
bool input_target_is_count_form() {
    if (token->kind != TK_IDENT) {
        return false;
    }
    Token* next = token->next;
    if (!next || next->kind != TK_SYMBOL || next->len != 1 || next->str[0] != '[') {
        return false;
    }
    return !ident_is_bound(token);
}

// 長さ・個数として書かれた式が、リテラルだけからなる定数形か
// どうかを判定し、定数形なら値を返す（
// 負の長さのリテラルはコンパイルエラーにするための判定）。
// 整数リテラルと、リテラル同士の + - *（単項マイナスは 0 - x の
// 形なので二項に含まれる）を畳み込む。畳み込みは実行時の整数
// 演算と同じラップ（符号なし演算経由）で行うため、定数形の値は
// 実行時に得られる値と一致する。それ以外（変数・呼び出しなど）
// は定数形ではない
bool const_int_value(Node* node, long* out) {
    if (!node) {
        return false;
    }
    if (node->kind == ND_NUM) {
        *out = node->val;
        return true;
    }
    if (node->kind == ND_UNARY && node->op.unop == OP_BITNOT) {
        long v;
        if (!const_int_value(node->left_child, &v)) {
            return false;
        }
        *out = (long)~(unsigned long)v;
        return true;
    }
    if (node->kind == ND_SIGN_SUGAR) {
        long value;
        if (!const_int_value(node->right_child, &value)) {
            return false;
        }
        *out = node->unary_plus ? value : (long)(0UL - (unsigned long)value);
        return true;
    }
    if (node->kind == ND_BINOP) {
        long l;
        long r;
        if (!const_int_value(node->left_child, &l) || !const_int_value(node->right_child, &r)) {
            return false;
        }
        switch (node->op.binop) {
            case OP_ADD: *out = (long)((unsigned long)l + (unsigned long)r); return true;
            case OP_SUB: *out = (long)((unsigned long)l - (unsigned long)r); return true;
            case OP_MUL: *out = (long)((unsigned long)l * (unsigned long)r); return true;
            case OP_WADD: *out = (long)((unsigned long)l + (unsigned long)r); return true;
            case OP_WSUB: *out = (long)((unsigned long)l - (unsigned long)r); return true;
            case OP_WMUL: *out = (long)((unsigned long)l * (unsigned long)r); return true;
            // ビット演算も実行時と同じ意味で畳む。
            // シフト量が負の形は定数形として扱わない（型検査が
            // コンパイルエラーにする）。64以上は実行時と同じく
            // 左シフトは 0、右シフトは符号拡張の結果になる
            case OP_BITAND: *out = (long)((unsigned long)l & (unsigned long)r); return true;
            case OP_BITOR: *out = (long)((unsigned long)l | (unsigned long)r); return true;
            case OP_BITXOR: *out = (long)((unsigned long)l ^ (unsigned long)r); return true;
            case OP_SHL:
                if (r < 0) return false;
                *out = r >= 64 ? 0 : (long)((unsigned long)l << r);
                return true;
            case OP_SHR:
                if (r < 0) return false;
                *out = r >= 64 ? (l < 0 ? -1 : 0) : (long)(l >> r);
                return true;
            default: return false;
        }
    }
    return false;
}

// 個数形の対象 `名前[個数式][個数式]...` を読み、基底名トークンと、
// 個数式の並び（next で連結）を返す（n 次元に対応。
// 角括弧の並びは全て個数として読む）。角括弧の継続は、空白区切りの
// 対象継続と同じく同じ行の中だけとする（次の行の先頭の `[` を飲み
// 込まない）。呼び出し前に input_target_is_count_form() で判定する
// こと。個数式の解析条件は parse_input_target と同じ
// （suppress_multi を立てる）
Node* parse_input_count(Token** name_out) {
    *name_out = consume_ident();
    return parse_input_count_brackets();
}

// 個数形の角括弧列 `[個数式][個数式]...` だけを読む（基底名は呼び出し
// 側で消費済み。入力修飾子 `-` の個数形 `a-[n]` が使う）
Node* parse_input_count_brackets() {
    Node head;
    head.next = NULL;
    Node* cur = &head;
    do {
        consume("[");
        bool saved = suppress_multi;
        int saved_suite = suite_lambda_ctx;
        suppress_multi = true;
        suite_lambda_ctx = SUITE_CTX_NONE;
        expr_depth++;
        Token* count_tok = token;
        cur->next = expr();
        expr_depth--;
        suite_lambda_ctx = saved_suite;
        suppress_multi = saved;
        // 個数がリテラルの負数ならコンパイルエラー。
        // 実行時に決まる負数は展開先で 0 に丸められる
        long cv;
        if (const_int_value(cur->next, &cv) && cv < 0) {
            error_at(token_start(count_tok), token_end(count_tok), "個数に負の数は指定できません");
        }
        cur = cur->next;
        expect("]");
    } while (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '['
             && token->prev && token->line == token->prev->line);
    return head.next;
}

// 真理値リテラル: 式の位置で `true` / `T` を真、`false` / `F`
// を偽として扱う。該当すれば 1 / 0、しなければ -1 を返す。型の位置
// （型パラメータ `T` など）やメンバ名は primary を通らないので、
// この変換の影響を受けない
static int bool_literal_value(Token* tok) {
    if (tok->len == 4 && !memcmp(tok->str, "true", 4)) {
        return 1;
    }
    if (tok->len == 5 && !memcmp(tok->str, "false", 5)) {
        return 0;
    }
    if (tok->len == 1 && tok->str[0] == 'T') {
        return 1;
    }
    if (tok->len == 1 && tok->str[0] == 'F') {
        return 0;
    }
    return -1;
}

// 括弧の中（深さ1）に単独の `=` があるか。`(a, b = 1, 2)` の
// 括弧つき複数代入は、内側の式として読む従来の形を保つ必要がある
// ため、Pos リテラルとして読む前にトークン列だけで振り分ける。
// 括弧・角括弧・波括弧の入れ子の中の `=` は数えない（ラムダ本体
// などの代入を、並びの代入と誤認しないため）
static bool paren_has_top_assign() {
    int depth = 0;
    for (Token* t = token; t && t->kind != TK_EOF; t = t->next) {
        if (t->kind != TK_SYMBOL) {
            continue;
        }
        if (t->len == 1 && (t->str[0] == '(' || t->str[0] == '[' || t->str[0] == '{')) {
            depth++;
        } else if (t->len == 1 && (t->str[0] == ')' || t->str[0] == ']' || t->str[0] == '}')) {
            if (depth == 0) {
                return false;
            }
            depth--;
        } else if (depth == 0 && t->len == 1 && t->str[0] == '=') {
            return true;
        }
    }
    return false;
}

// 括弧で囲まれた式を読む。開き括弧は消費済み。
// 中身がカンマ区切りの並びならタプルリテラルとして
// 読む。要素が1つだけでカンマが無ければ従来どおりの括弧式、
// `(x,)` は1要素タプル。Pos リテラルは `{x, y}` で、
// `(...)` はタプル専用。`(x, y) -> 式` の
// ラムダは assign 側で先に振り分けられるため、ここへは来ない
static Node* paren_expr(Token* open) {
    int saved_suite = suite_lambda_ctx;
    suite_lambda_ctx = SUITE_CTX_NONE;
    if (paren_has_top_assign()) {
        expr_depth++;
        Node* node = expr();
        expr_depth--;
        suite_lambda_ctx = saved_suite;
        expect(")");
        return node;
    }
    expr_depth++;
    bool saved = suppress_multi;
    suppress_multi = true;
    Node* first = expr();
    if (!consume(",")) {
        suppress_multi = saved;
        expr_depth--;
        suite_lambda_ctx = saved_suite;
        expect(")");
        return first;
    }
    Node head;
    head.next = NULL;
    Node* cur = &head;
    cur->next = first;
    cur = cur->next;
    int count = 1;
    // 末尾のカンマ（`(x,)` や `(1, 2,)`）も許す
    bool at_close = token->kind == TK_SYMBOL && token->len == 1
        && token->str[0] == ')';
    while (!at_close) {
        cur->next = expr();
        cur = cur->next;
        count++;
        if (!consume(",")) {
            break;
        }
        at_close = token->kind == TK_SYMBOL && token->len == 1
            && token->str[0] == ')';
    }
    suppress_multi = saved;
    expr_depth--;
    suite_lambda_ctx = saved_suite;
    expect(")");
    Node* node = create_node(ND_TUPLE);
    node->tok = open;
    node->args = head.next;
    node->array_len = count;
    return node;
}

// 波括弧リテラル。式の位置の `{` から読む:
//   `{x, y}` / `{x, y, z}` は Pos2 / Pos3 のリテラル（従来の
//   `(x, y)` と全く同じ構築ノードにするため、生成コードは変わらない）
//   `{k1: v1, ...}` は Dict リテラル（最初の要素の直後に `:`）
//   `{}` は空の Dict リテラル
// 文頭の `{` はブロックとして parse.c が読むため、ここへは来ない
static Node* brace_literal(Token* open) {
    token = token->next;
    if (consume("}")) {
        Node* node = create_node(ND_DICTLIT);
        node->tok = open;
        node->array_len = 0;
        return node;
    }
    expr_depth++;
    int saved_suite = suite_lambda_ctx;
    suite_lambda_ctx = SUITE_CTX_NONE;
    bool saved_multi = suppress_multi;
    bool saved_anno = suppress_anno;
    suppress_multi = true;
    suppress_anno = true;
    Node* first = expr();
    if (consume(":")) {
        // Dict リテラル: キーと値を交互に args へ並べる
        Node head;
        head.next = NULL;
        Node* cur = &head;
        cur->next = first;
        cur = cur->next;
        cur->next = expr();
        cur = cur->next;
        int pairs = 1;
        while (consume(",")) {
            if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '}') {
                break;
            }
            cur->next = expr();
            cur = cur->next;
            expect(":");
            cur->next = expr();
            cur = cur->next;
            pairs++;
        }
        suppress_multi = saved_multi;
        suppress_anno = saved_anno;
        suite_lambda_ctx = saved_suite;
        expr_depth--;
        expect("}");
        Node* node = create_node(ND_DICTLIT);
        node->tok = open;
        node->args = head.next;
        node->array_len = pairs;
        return node;
    }
    if (consume(",")) {
        Node head;
        head.next = NULL;
        Node* cur = &head;
        cur->next = first;
        cur = cur->next;
        int count = 1;
        bool at_close = token->kind == TK_SYMBOL && token->len == 1
            && token->str[0] == '}';
        while (!at_close) {
            cur->next = expr();
            cur = cur->next;
            count++;
            if (!consume(",")) {
                break;
            }
            at_close = token->kind == TK_SYMBOL && token->len == 1
                && token->str[0] == '}';
        }
        suppress_multi = saved_multi;
        suppress_anno = saved_anno;
        suite_lambda_ctx = saved_suite;
        expr_depth--;
        expect("}");
        if (count == 2 || count == 3) {
            Node* node = create_node(ND_POSLIT);
            node->val = count;
            node->tok = open;
            node->args = head.next;
            return node;
        }
        error_at(token_start(open), token_end(open), "`{...}`のリテラルは要素2個か3個の`Pos2` / `Pos3`か、`{キー: 値}`の Dict リテラルだけです（%d個の要素が指定されています）。組には`(...)`、並びには`[...]`を使ってください", count);
    }
    suppress_multi = saved_multi;
    suppress_anno = saved_anno;
    suite_lambda_ctx = saved_suite;
    expr_depth--;
    expect("}");
    error_at(token_start(open), token_end(open), "`{式}`の形は使えません。Pos リテラルは`{x, y}`、Dict リテラルは`{キー: 値}`の形で書いてください");
    return first;
}

// 式部の中の位置 p がリテラルの開始かどうか。引用符そのものか、
// 識別子の境界にある `f` + 引用符（入れ子の f-string）なら開始。
// start は式部の先頭で、そこでは直前が `{` なので常に境界になる。
// 識別子の途中の `f`（例: `xf"..."` の `f`）は開始ではない
static bool fstr_at_literal(char* p, char* start) {
    if (*p == '"' || *p == '\'') {
        return true;
    }
    if (*p == 'f' && (p[1] == '"' || p[1] == '\'')) {
        if (p == start) {
            return true;
        }
        char c = p[-1];
        return !(('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || c == '_' || ('0' <= c && c <= '9'));
    }
    return false;
}

// f-string の式部 [es, q) を、その場でトークン化して式として読む。
// q は対応する `}` の位置で、一時的に '\0' を置くことで部分文字列
// だけを tokenize できる。トークンは実ソースを指すため、式の中の
// エラー位置は正確になる。この間は文単位のエラー回復を切り、式部
// のエラーを字句解析エラーと同じ「チェック全体の打ち切り」にす
// る（longjmp で復元処理が飛ばされても、検査自体が終わるため
// 大域状態の不整合が残らない）
static Node* parse_fstr_expr(char* es, char* q, Token* ftok) {
    // コメントは式部の終端判定（文字列の読み飛ばし）と相性が悪く、
    // 部分トークン化では行末まで読み飛ばされて式が黙って欠ける
    // ため、文字列の外にあれば明示的にエラーにする
    for (char* p = es; p < q;) {
        if (fstr_at_literal(p, es)) {
            p = fstr_skip_literal(p);
            continue;
        }
        if (p[0] == '#' || (p[0] == '/' && p + 1 < q && p[1] == '*')) {
            int mlen = (p[0] == '#') ? 1 : 2;
            error_at(p - src, p - src + mlen, "f-string の式の中ではコメントは書けません");
        }
        p++;
    }
    char saved = *q;
    *q = '\0';
    Token* saved_token = token;
    int saved_filter_depth = comp_filter_depth;
    comp_filter_depth = -1;
    jmp_buf* saved_recover = error_capture_set_recover(NULL);
    bool saved_anno = suppress_anno;
    bool saved_multi = suppress_multi;
    int saved_suite = suite_lambda_ctx;
    suppress_anno = true;
    suppress_multi = true;
    suite_lambda_ctx = SUITE_CTX_NONE;
    token = tokenize(es);
    Node* e = expr();
    comp_filter_depth = saved_filter_depth;
    suppress_anno = saved_anno;
    suppress_multi = saved_multi;
    suite_lambda_ctx = saved_suite;
    error_capture_set_recover(saved_recover);
    Token* after = token;
    token = saved_token;
    *q = saved;
    if (after->kind == TK_SYMBOL && after->len == 1 && after->str[0] == ':') {
        // 式として読めた後に残る深さ0の `:` は書式指定（スライスや
        // 型注釈の `:` は式の内側で消費される）
        error_at(token_start(after), token_end(after), "f-string の書式指定（`:`以降）は未対応です");
    }
    if (after->kind != TK_EOF) {
        error_at(token_start(after), token_end(after), "f-string の式の後に %s は書けません", token_text(after));
    }
    if (e->kind == ND_ASSIGN && e->anno) {
        error_at(token_start(e->tok), token_end(e->tok), "f-string の式に型注釈つき代入は書けません");
    }
    (void)ftok;
    return e;
}

// f-string リテラル。現在のトークンが TK_FSTR の状態で
// 呼ぶ。生の内側テキストをリテラル部と式部に分割し、リテラル部は
// 通常の文字列リテラルと同じノードに、全体は ND_FSTR（args が
// 部品の並び）にする。補間が1つも無ければ、通常の文字列リテラル
// のノードをそのまま返す
static Node* parse_fstring(Token* ftok) {
    char* raw = ftok->str;
    char quote = raw[1];
    char* inner = raw + 2;
    char* inner_end = raw + ftok->len - 1;
    token = token->next;
    Node* head = NULL;
    Node** tail = &head;
    bool has_expr = false;
    char* p = inner;
    char* lit = inner;
    while (p < inner_end) {
        if (p[0] == '\\') {
            p += 2;
            continue;
        }
        if (p[0] == '{') {
            if (p > lit) {
                int dlen;
                char* decoded = decode_fstr_literal(lit, p, &dlen, raw, quote);
                *tail = reserve_fixed_string(ftok, decoded, dlen, false);
                tail = &(*tail)->next;
            }
            char* es = p + 1;
            char* q = es;
            while (true) {
                if (fstr_at_literal(q, es)) {
                    q = fstr_skip_literal(q);
                    continue;
                }
                if (*q == '}') {
                    break;
                }
                q++;
            }
            *tail = parse_fstr_expr(es, q, ftok);
            tail = &(*tail)->next;
            has_expr = true;
            p = q + 1;
            lit = p;
            continue;
        }
        p++;
    }
    if (inner_end > lit) {
        int dlen;
        char* decoded = decode_fstr_literal(lit, inner_end, &dlen, raw, quote);
        *tail = reserve_fixed_string(ftok, decoded, dlen, false);
        tail = &(*tail)->next;
    }
    if (!has_expr) {
        if (!head) {
            // f"" : 空の文字列リテラル
            return reserve_fixed_string(ftok, "", 0, false);
        }
        return head;
    }
    Node* node = create_node(ND_FSTR);
    node->tok = ftok;
    node->args = head;
    return node;
}

// スカラー min / max の組み込みの一時スロット。名前が
// min / max の呼び出しに2枠を投機的に確保しておく（組み込みとして
// 書き換えるかどうかは typecheck が決める。ユーザ定義の同名関数が
// あれば使われないまま残る。ND_OPASSIGN の一時置き場と同じ方式）
static void reserve_minmax_slots(Node* node) {
    if (node->len == 3 && (!memcmp(node->name, "min", 3) || !memcmp(node->name, "max", 3))) {
        register_any();
        node->offset = locals->offset;
        register_any();
    }
}

// `a, b = in<型>` が型の値を分解する形か（タプルと Pos2 / Pos3）
static bool input_type_unpacks(Type* t) {
    return t->kind == TY_TUPLE
        || (t->kind == TY_CLASS && t->klass->len == 3 && !memcmp(t->klass->name, "Pos", 3));
}

static Node* primary() {
    Node* node;
    if (token->kind == TK_KEYWORD && token->keyword == KW_FN) {
        error_at(token_start(token), token_end(token),
            "旧形式の`fn`ラムダは廃止されました。式本体は`(引数) => 式`、複数文は`(引数) =>:`とインデントした本体で書いてください");
    }
    if (token->kind == TK_KEYWORD && (token->keyword == KW_IN || token->keyword == KW_IN_STR || token->keyword == KW_IN_LINE)) {
        // 入力構文: in / in<型>、その後ろに [n] / [h][w]。in_str は
        // in<str> の別名。in_line は1行を読む
        Token* kw = token;
        int mode = token->keyword == KW_IN ? 0 : token->keyword == KW_IN_STR ? 1 : 2;
        token = token->next;
        node = create_node(ND_INPUT);
        node->tok = kw;
        node->val = mode == 2 ? 2 : 0;
        if (mode == 1) {
            node->ctor_targs[0] = find_class("str", 3)->type;
            node->ctor_targ_count = 1;
        } else if (mode == 0 && input_type_ahead()) {
            consume("<");
            node->ctor_targs[0] = parse_type();
            node->ctor_targ_count = 1;
            expect_type_end();
        }
        Node* args = NULL;
        Node** tail = &args;
        int nb = 0;
        while (consume("[")) {
            expr_depth++;
            int saved_suite = suite_lambda_ctx;
            suite_lambda_ctx = SUITE_CTX_NONE;
            Node* elem = expr();
            suite_lambda_ctx = saved_suite;
            expr_depth--;
            expect("]");
            *tail = elem;
            tail = &elem->next;
            nb++;
        }
        if (mode == 2 && nb > 0) {
            error_at(token_start(kw), token_end(kw), "`in_line`に添え字は付けられません");
        }
        if (nb > 2) {
            error_at(token_start(kw), token_end(kw), "`%.*s`の添え字は2個までです", kw->len, kw->str);
        }
        node->args = args;
        return node;
    }
    Token* ident_token = consume_ident();
    // 文字列リテラルの分岐は識別子が先行していない場合だけ。
    // `b "end"` のような並置では識別子側を返し、文字列は呼び出し側
    // の文脈に残す（識別子を捨てない）
    if (!ident_token && token->kind == TK_FSTR) {
        node = parse_fstring(token);
    } else if (!ident_token && token->kind == TK_STR) {
        node = reserve_string(token, token);
        token = token->next;
    } else if (!ident_token && token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '[') {
        Token* bracket = token;
        token = token->next;
        node = array_literal();
        node->tok = bracket;
    } else if (ident_token && bool_literal_value(ident_token) >= 0) {
        // 真理値リテラル。変数の解決より優先する: この4つの
        // 綴りは式の位置では変数名として使えない
        node = create_node(ND_BOOL);
        node->val = bool_literal_value(ident_token);
        node->name = ident_token->str;
        node->len = ident_token->len;
        node->tok = ident_token;
    } else if (ident_token && ident_token->len == 3 && !memcmp(ident_token->str, "INF", 3)) {
        // inf リテラル。真理値リテラルと同じ流儀で、
        // 変数の解決より優先する: 式の位置の `INF` は変数名として
        // 使えない
        node = create_node(ND_INFLIT);
        node->val = SPELL_INF_VALUE;
        node->name = ident_token->str;
        node->len = ident_token->len;
        node->tok = ident_token;
    } else if (ident_token && ident_token->len == 7 && !memcmp(ident_token->str, "INT_MAX", 7)) {
        // int 最大値リテラル。`INF` や真理値リテラルと同じく、
        // 式の位置では変数名として使えず再代入できない
        node = create_node(ND_NUM);
        node->val = LONG_MAX;
        node->name = ident_token->str;
        node->len = ident_token->len;
        node->tok = ident_token;
    } else if (ident_token && ident_token->len == 7 && !memcmp(ident_token->str, "INT_MIN", 7)) {
        // int 最小値リテラル。負のリテラル表記では直接書けない -2^63 を
        // ND_NUM として直接表す
        node = create_node(ND_NUM);
        node->val = LONG_MIN;
        node->name = ident_token->str;
        node->len = ident_token->len;
        node->tok = ident_token;
    } else if (ident_token && token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '(' && ident_is_value_call(ident_token)) {
        // 変数に収まった関数値の呼び出しは、名前呼び出しではなく値経由にする。
        // `(` は後置ループ側で ND_VCALL として消費する
        node = create_ident_node(ident_token);
    } else if (ident_token && ctor_typeargs_ahead(ident_token)) {
        // 構築時の明示的な型引数: `名前<型, ...>(引数...)`。
        // 型引数は構築呼び出し専用で、呼び出しなしの形は作らない。
        // 型引数の読み取りは型注釈と同じ parse_type を使うため、入れ子
        // （Deque<Deque<int>>）の `>>` 分割もそちらに任せられる
        node = create_node(ND_FUNCALL);
        node->name = ident_token->str;
        node->len = ident_token->len;
        node->tok = ident_token;
        consume("<");
        do {
            Type* ta = parse_type_arg(find_class(ident_token->str, ident_token->len), node->ctor_targ_count);
            if (node->ctor_targ_count < MAX_TPARAMS) {
                node->ctor_targs[node->ctor_targ_count] = ta;
            }
            node->ctor_targ_count++;
        } while (consume(","));
        expect_type_end();
        expect("(");
        node->args = parse_args();
        reserve_minmax_slots(node);
    } else if (ident_token && typearg_ctor_ahead(ident_token)) {
        // 型を引数に渡す構築: `Deque(int)` のように、引数が
        // 型1つだけなら「要素型の指定＋ゼロ値ファクトリの自動生成」
        // として扱う。要素型は構築時の型引数として記録し、ファクトリ
        // 引数そのものは typecheck が合成する（ctor_type_arg）
        node = create_node(ND_FUNCALL);
        node->name = ident_token->str;
        node->len = ident_token->len;
        node->tok = ident_token;
        consume("(");
        node->ctor_targs[0] = parse_type();
        node->ctor_targ_count = 1;
        node->ctor_type_arg = true;
        expect(")");
        reserve_minmax_slots(node);
    } else if (ident_token && consume("(")) {
        node = create_node(ND_FUNCALL);
        node->name = ident_token->str;
        node->len = ident_token->len;
        node->tok = ident_token;
        // print だけは名前つき引数（sep / end）を読み分ける
        if (ident_token->len == 5 && !memcmp(ident_token->str, "print", 5)) {
            node->args = parse_print_args(node);
        } else if (ident_token->len == 5 && !memcmp(ident_token->str, "debug", 5)) {
            node->args = parse_debug_args();
        } else {
            node->args = parse_args();
        }
        reserve_minmax_slots(node);
    } else if (ident_token) {
        node = create_ident_node(ident_token);
    } else if (!ident_token && token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '{') {
        // 波括弧リテラル: Pos リテラルと Dict リテラル
        node = brace_literal(token);
    } else if (consume("(")) {
        node = paren_expr(token->prev);
    } else if (token->kind == TK_FLOAT) {
        node = create_node(ND_FLOAT);
        node->fval = token->fval;
        node->tok = token;
        token = token->next;
    } else {
        Token* num_tok = token;
        long num = expect_number();
        node = create_number_node(num);
        node->tok = num_tok;
    }
    while (true) {
        Token* postfix_tok = token;
        if (at_expr_line_break()) {
            break;
        }
        if (consume("(")) {
            // 値経由の呼び出し: 関数値・ラムダ・括弧つき式などの直後の `(`
            Node* call = create_node(ND_VCALL);
            call->tok = postfix_tok;
            call->left_child = node;
            call->args = parse_args();
            node = call;
            continue;
        }
        bool inc = consume("++");
        if (inc || consume("--")) {
            Node* assign_node = create_node(ND_OPASSIGN);
            // 対象の動的な部分（オブジェクト・添え字）を1回だけ評価
            // するための一時スロットを2つ確保しておく（使うか
            // どうかは typecheck の check_assign が対象の形で決める）
            register_any();
            assign_node->offset = locals->offset;
            register_any();
            assign_node->op.binop = inc ? OP_ADD : OP_SUB;
            assign_node->tok = postfix_tok;
            assign_node->left_child = node;
            node = assign_node;
            continue;
        }
        if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '?'
                && token->next && token->next->kind == TK_SYMBOL && token->next->len == 1 && token->next->str[0] == '['
                && (expr_depth > 0 || token->next->line == token->line)) {
            // 安全添え字: 対象の直後の `?` と、それに続く
            // 添え字の連鎖 `[i][j]...`。`?` の直後に `[` が続く場合
            // 場合は安全添字として読む。それ以外の `?` は
            // conditional_tail または文のパーサーに委ねる。改行が文終端になる
            // 文脈（入れ子の外）では、角括弧の継続は個数形の入力
            // 対象と同じく同じ行の中だけとする。括弧の中では通常の
            // 添え字と同じく行をまたげる
            Token* q_tok = token;
            token = token->next;
            Node* snode = create_node(ND_SAFEIDX);
            snode->tok = q_tok;
            snode->left_child = node;
            Node head;
            head.next = NULL;
            Node* cur = &head;
            int nb = 0;
            while (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '['
                    && (expr_depth > 0 || nb == 0 || token->line == token->prev->line)) {
                consume("[");
                expr_depth++;
                int saved_suite = suite_lambda_ctx;
                suite_lambda_ctx = SUITE_CTX_NONE;
                // 角括弧の中では `:` はスライスの印なので、型注釈の
                // 判定は先読み方式にする（条件式と同じ）
                bool saved_anno = suppress_anno;
                suppress_anno = true;
                cur->next = expr();
                suppress_anno = saved_anno;
                suite_lambda_ctx = saved_suite;
                expr_depth--;
                cur = cur->next;
                if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == ':') {
                    // 安全添え字の中のスライスは対象外
                    error_at(token_start(token), token_end(token), "安全添え字の中ではスライスは使えません");
                }
                expect("]");
                nb++;
            }
            snode->args = head.next;
            snode->array_len = nb;
            // 一時スロット: 先頭が対象の退避先、以降は段ごとの
            // （長さ・添え字・中間値）と Pos の退避先。角括弧1つは
            // 最大で Pos3 の3段に展開されるため、1つにつき10枠を
            // 確保する（使うかどうかは型検査が決める。Pos 添字の
            // 一時置き場と同じ方式）
            register_any();
            snode->offset = locals->offset;
            for (int i = 0; i < nb * 10; i++) {
                register_any();
            }
            node = snode;
            continue;
        }
        if (consume("[")) {
            expr_depth++;
            int saved_suite = suite_lambda_ctx;
            suite_lambda_ctx = SUITE_CTX_NONE;
            // スライス: `[下限:上限]` の形。端は省略でき、
            // 省略した側は NULL で運ぶ。ステップ（2つ目の `:`）は無い。
            // 角括弧の中では `:` はスライスの印なので、境界の式を
            // 読む間は型注釈の判定を先読み方式にする（条件式と同じ）
            bool saved_anno = suppress_anno;
            suppress_anno = true;
            Node* lo = NULL;
            Node* hi = NULL;
            bool is_slice = false;
            if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == ':') {
                is_slice = true;
            } else {
                lo = expr();
                if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == ':') {
                    is_slice = true;
                }
            }
            if (is_slice) {
                consume(":");
                if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == ':') {
                    error_at(token_start(token), token_end(token), "スライスにステップは指定できません");
                }
                if (!(token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == ']')) {
                    hi = expr();
                    if (token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == ':') {
                        error_at(token_start(token), token_end(token), "スライスにステップは指定できません");
                    }
                }
            }
            suppress_anno = saved_anno;
            suite_lambda_ctx = saved_suite;
            expr_depth--;
            expect("]");
            if (is_slice) {
                Node* snode = create_node(ND_SLICE);
                snode->tok = postfix_tok;
                snode->left_child = node;
                snode->right_child = lo;
                snode->args = hi;
                // 一時スロット: 対象・正規化前の下限・上限の退避先
                // の3枠（使うかどうかは型検査が決める。Pos 添字の
                // 一時置き場と同じ方式）
                register_any();
                snode->offset = locals->offset;
                register_any();
                register_any();
                node = snode;
                continue;
            }
            Node* new_node = create_node(ND_INDEX);
            new_node->tok = postfix_tok;
            new_node->left_child = node;
            new_node->right_child = lo;
            // Pos 添字の糖衣で使う一時置き場。添字の型は
            // パース時点では分からないため、全ての添字式に1枠ずつ
            // 確保しておき、使うかどうかは型検査が決める（複数代入の
            // 一時置き場と同じ方式）
            register_any();
            new_node->offset = locals->offset;
            node = new_node;
            continue;
        }
        if (!consume(".")) {
            break;
        }
        Token* member_token = consume_ident();
        if (!member_token) {
            char* actual = token_text(token);
            if (actual) {
                error_at(token_start(token), token_end(token), "フィールド名が必要ですが、%sが指定されています", actual);
            } else {
                error_at(token_start(token), token_end(token), "フィールド名が必要ですが、ファイルの末尾に達しました");
            }
        }
        Node* new_node = create_node(ND_MEMBER);
        new_node->left_child = node;
        new_node->name = member_token->str;
        new_node->len = member_token->len;
        new_node->tok = member_token;
        node = new_node;
        if (!at_expr_line_break() && consume("(")) {
            new_node->kind = ND_MCALL;
            new_node->args = parse_args();
        }
    }
    return node;
}

static Node* power();

static Node* unary() {
    // 冪乗の `**` が被演算子の位置に現れたら、二重の参照外しとして
    // `*` 2つに割る。`**p`（ポインタのポインタの参照
    // 外し）は従来から書ける形で、冪乗の `**` は primary の後ろで
    // だけ消費されるため、現れた位置で判別できる
    if (token->kind == TK_SYMBOL && token->len == 2 && !memcmp(token->str, "**", 2)) {
        Token* second = calloc(1, sizeof(Token));
        second->kind = TK_SYMBOL;
        second->str = token->str + 1;
        second->len = 1;
        second->line = token->line;
        second->prev = token;
        second->next = token->next;
        if (token->next) {
            token->next->prev = second;
        }
        token->next = second;
        token->len = 1;
    }
    Token* op_tok = token;
    bool plus = consume("+");
    if (plus || consume("-")) {
        // 単項符号は冪乗より弱く結ぶ。
        Node* node = create_node(ND_SIGN_SUGAR);
        node->op.binop = plus ? OP_ADD : OP_SUB;
        node->unary_plus = plus;
        node->tok = op_tok;
        node->right_child = power();
        return node;
    } else if (consume("*")) {
        Node* node = create_node(ND_UNARY);
        node->op.unop = OP_DEREF;
        node->tok = op_tok;
        node->left_child = unary();
        return node;
    } else if (consume("&")) {
        Node* node = create_node(ND_UNARY);
        node->op.unop = OP_ADDR;
        node->tok = op_tok;
        node->left_child = unary();
        keep_global_of_address(node->left_child);
        return node;
    } else if (consume("~")) {
        // ビット反転。`!` と同じく単項の前置で強く結ぶ
        Node* node = create_node(ND_UNARY);
        node->op.unop = OP_BITNOT;
        node->tok = op_tok;
        node->left_child = unary();
        return node;
    } else if (consume("!")) {
        // `!` は単項の前置で強く結ぶ。`not` は Python 準拠で比較より
        // 弱い logical_not() で扱う
        Node* node = create_node(ND_UNARY);
        node->op.unop = OP_NOT;
        node->tok = op_tok;
        node->left_child = unary();
        return node;
    }
    return power();
}

// 冪乗: `*` より強く結び、右結合（`2 ** 3 ** 2` = 512）。
// 底は primary（末尾の呼び出し・添え字・メンバまで）、指数は unary で
// 読むため、指数側の単項マイナス（`2 ** -1`）と右結合の入れ子が
// どちらも自然に通る（Python の文法と同じ形）。継続は同じ行の中だけ
static Node* power() {
    Node* node = primary();
    Token* op_tok = token;
    if (!at_expr_line_break() && consume("**")) {
        Node* exp = unary();
        node = create_binary_operation_node(OP_POW, node, exp);
        node->tok = op_tok;
    }
    return node;
}

static Node* mul() {
    Node* node = unary();
    while (true) {
        Token* op_tok = token;
        if (at_expr_line_break()) {
            break;
        }
        if (consume("*%")) {
            node = create_binary_operation_node(OP_WMUL, node, unary());
            node->tok = op_tok;
        } else if (consume("*")) {
            node = create_binary_operation_node(OP_MUL, node, unary());
            node->tok = op_tok;
        } else if (consume("//")) {
            // 分数演算子: `*` `/` と同じ強さで左結合。
            // frac 化は型検査で行う（OP_FDIV のまま渡す）
            node = create_binary_operation_node(OP_FDIV, node, unary());
            node->tok = op_tok;
        } else if (consume("/^")) {
            node = create_binary_operation_node(OP_CEILDIV, node, unary());
            node->tok = op_tok;
        } else if (consume("/")) {
            node = create_binary_operation_node(OP_DIV, node, unary());
            node->tok = op_tok;
        } else if (consume("%")) {
            node = create_binary_operation_node(OP_MOD, node, unary());
            node->tok = op_tok;
        } else {
            break;
        }
    }
    return node;
}

static Node* add() {
    Node* node = mul();
    while (true) {
        Token* op_tok = token;
        if (at_expr_line_break()) {
            break;
        }
        if (consume("+%")) {
            node = create_binary_operation_node(OP_WADD, node, mul());
            node->tok = op_tok;
        } else if (consume("-%")) {
            node = create_binary_operation_node(OP_WSUB, node, mul());
            node->tok = op_tok;
        } else if (consume("+")) {
            node = create_binary_operation_node(OP_ADD, node, mul());
            node->tok = op_tok;
        } else if (consume("-")) {
            node = create_binary_operation_node(OP_SUB, node, mul());
            node->tok = op_tok;
        } else {
            break;
        }
    }
    return node;
}

// 比較が1つだけなら従来どおりの二項演算、2つ以上連なれば ND_CHAIN にする
static Node* make_cmp_chain(Node* first, Node* pairs, int npairs) {
    if (npairs == 1) {
        Node* single;
        if (pairs->val) {
            single = create_binary_operation_node(pairs->op.binop, pairs->left_child, first);
        } else {
            single = create_binary_operation_node(pairs->op.binop, first, pairs->left_child);
        }
        single->tok = pairs->tok;
        return single;
    }
    Node* node = create_node(ND_CHAIN);
    node->tok = pairs->tok;
    node->left_child = first;
    node->body = pairs;
    register_any();
    node->offset = locals->offset;
    register_any();
    return node;
}


// ビット演算の優先順位は Python 準拠:
// `<<` / `>>` > `&` > `^` > `|` で、比較より強く `+` / `-` より弱い。
// 文頭の糖衣（`<<` 出力・`>>` 入力・`|` else・`^` continue・
// 前置 `&` アドレス）とは位置が違うため衝突しない
static Node* shift() {
    Node* node = add();
    while (true) {
        Token* op_tok = token;
        if (at_expr_line_break()) {
            break;
        }
        if (consume("<<")) {
            node = create_binary_operation_node(OP_SHL, node, add());
            node->tok = op_tok;
        } else if (consume(">>")) {
            node = create_binary_operation_node(OP_SHR, node, add());
            node->tok = op_tok;
        } else {
            break;
        }
    }
    return node;
}

static Node* bitand() {
    Node* node = shift();
    while (!at_expr_line_break() && consume("&")) {
        Token* op_tok = token->prev;
        node = create_binary_operation_node(OP_BITAND, node, shift());
        node->tok = op_tok;
    }
    return node;
}

static Node* bitxor() {
    Node* node = bitand();
    while (!at_expr_line_break() && consume("^")) {
        Token* op_tok = token->prev;
        node = create_binary_operation_node(OP_BITXOR, node, bitand());
        node->tok = op_tok;
    }
    return node;
}

static Node* bitor() {
    Node* node = bitxor();
    while (token != conditional_bar && !at_expr_line_break() && consume("|")) {
        Token* op_tok = token->prev;
        node = create_binary_operation_node(OP_BITOR, node, bitxor());
        node->tok = op_tok;
    }
    return node;
}

static bool read_cmp_op(BinOp* op, bool* swapped) {
    if (at_expr_line_break()) {
        return false;
    }
    *swapped = false;
    if (consume("<=")) {
        *op = OP_LE;
    } else if (consume(">=")) {
        *op = OP_LE;
        *swapped = true;
    } else if (consume("<")) {
        *op = OP_LT;
    } else if (consume(">")) {
        *op = OP_LT;
        *swapped = true;
    } else if (consume("==")) {
        *op = OP_EQ;
    } else if (consume("!=")) {
        *op = OP_NE;
    } else if (token->kind == TK_KEYWORD && token->keyword == KW_IN) {
        // 所属判定 `in`: 比較演算子と同じ段で読み、連鎖比較の
        // 仕組みにもそのまま乗る。オペランド位置の `in`（入力）は
        // primary が扱うため、ここへ来るのは被演算子の後ろだけ
        token = token->next;
        *op = OP_IN;
    } else if (token->kind == TK_KEYWORD && token->keyword == KW_NOT
            && token->next && token->next->kind == TK_KEYWORD
            && token->next->keyword == KW_IN
            && token->next->line == token->line) {
        // 否定形 `not in`。`not` の後ろに同じ行で `in` が
        // 続く場合だけ2語で1つの演算子として読む
        token = token->next->next;
        *op = OP_NOTIN;
    } else {
        return false;
    }
    return true;
}

static Node* equality() {
    Node* first = bitor();
    BinOp op;
    bool swapped;
    Token* op_tok = token;
    if (!read_cmp_op(&op, &swapped)) {
        return first;
    }
    Node* pairs = NULL;
    Node** tail = &pairs;
    int npairs = 0;
    while (true) {
        Node* pair = create_node(ND_BINOP);
        pair->op.binop = op;
        pair->tok = op_tok;
        pair->left_child = bitor();
        pair->val = swapped ? 1 : 0;
        *tail = pair;
        tail = &pair->next;
        npairs++;
        op_tok = token;
        if (!read_cmp_op(&op, &swapped)) {
            break;
        }
    }
    return make_cmp_chain(first, pairs, npairs);
}

static Node* logical_not() {
    Token* op_tok = token;
    // Python 準拠: `not` は比較より弱く、`and` / `or` より強い
    // （`not a == b` は `not (a == b)`）。`!` は従来どおり単項前置
    if (!at_expr_line_break() && consume_keyword(KW_NOT)) {
        Node* node = create_node(ND_UNARY);
        node->op.unop = OP_NOT;
        node->tok = op_tok;
        node->left_child = logical_not();
        return node;
    }
    return equality();
}

static Node* and() {
    Node* node = logical_not();
    Token* op_tok = token;
    // `and` は `&&` の英字形。意味も優先順位も完全に同じ
    if (!at_expr_line_break() && (consume("&&") || consume_keyword(KW_AND))) {
        node = create_binary_operation_node(OP_AND, node, and());
        node->tok = op_tok;
    }
    return node;
}

static Node* or() {
    Node* node = and();
    Token* op_tok = token;
    // `or` は `||` の英字形。意味も優先順位も完全に同じ
    if (!at_expr_line_break() && (consume("||") || consume_keyword(KW_OR))) {
        node = create_binary_operation_node(OP_OR, node, or());
        node->tok = op_tok;
    }
    return node;
}

static Node* range() {
    Node* node = or();
    Token* op_tok = token;
    int incl;
    if (at_expr_line_break()) {
        return node;
    }
    if (consume("..=")) {
        incl = 1;
    } else if (consume("..")) {
        incl = 0;
    } else {
        return node;
    }
    Node* rhs = or();
    Node* call = create_node(ND_RANGE_SUGAR);
    call->tok = op_tok;
    call->val = incl;
    call->left_child = node;
    call->right_child = rhs;
    return call;
}

static bool sym_is(Token* t, const char* symbol) {
    int len = (int)strlen(symbol);
    return t && t->kind == TK_SYMBOL && t->len == len && !memcmp(symbol, t->str, t->len);
}

// 記号形の条件では同じ深さの最初の | を区切りにする。
// スイートの直前では if が単文の開始でもあるため、else も先読みする。
static Token* find_conditional_separator(Token* op, bool symbolic) {
    int nesting = 0;
    for (Token* t = op->next; t->kind != TK_EOF; t = t->next) {
        if (nesting == 0) {
            if (t != op->next && expr_depth == 0 && t->line > t->prev->line
                    && token_ends_value(t->prev)) {
                return NULL;
            }
            if (symbolic ? sym_is(t, "|")
                         : t->kind == TK_KEYWORD && t->keyword == KW_ELSE) {
                return t;
            }
            if (sym_is(t, ")") || sym_is(t, "]") || sym_is(t, "}")
                    || sym_is(t, "{") || sym_is(t, ":") || sym_is(t, ",")
                    || sym_is(t, ";") || sym_is(t, "=")) {
                return NULL;
            }
            if (!symbolic && t != op->next && token_ends_value(t->prev)
                    && (t->kind == TK_IDENT || t->kind == TK_NUM
                        || (t->kind == TK_KEYWORD && (t->keyword == KW_IF
                            || t->keyword == KW_RETURN)))) {
                return NULL;
            }
        }
        if (sym_is(t, "(") || sym_is(t, "[") || sym_is(t, "{")) {
            nesting++;
        } else if (sym_is(t, ")") || sym_is(t, "]") || sym_is(t, "}")) {
            nesting--;
        }
    }
    return NULL;
}

static Node* conditional_tail(Node* value) {
    if (at_expr_line_break()) {
        return value;
    }
    Token* op = token;
    bool keyword = expr_depth != comp_filter_depth
        && op->kind == TK_KEYWORD && op->keyword == KW_IF
        && (!suppress_anno || find_conditional_separator(op, false));
    Token* bar = sym_is(op, "?") ? find_conditional_separator(op, true) : NULL;
    if (!keyword && !bar) {
        return value;
    }
    token = token->next;
    Node* node = create_node(ND_CONDITIONAL);
    node->tok = op;
    node->then = value;
    Token* saved_bar = conditional_bar;
    if (bar) conditional_bar = bar;
    node->cond = range();
    conditional_bar = saved_bar;
    if (bar) {
        expect("|");
    } else if (at_expr_line_break() || !consume_keyword(KW_ELSE)) {
        error_at(token_start(token), token_end(token), "条件式には else が必要です");
    }
    node->els = lambda_fat_arrow_ahead() ? parse_fat_lambda(token)
                                        : conditional_tail(range());
    return node;
}

// 構築時の明示的な型引数 `名前<型, ...>(` が続くかの先読み。
// トークン列だけを見て判定し、消費はしない。対象はクラス名だけで、
// 変数に隠れている名前は値として扱う（比較式 `a < b > (c)` の形を
// 壊さないため）。角括弧の対応だけを数え、`>>` / `>>>` は複数の
// 閉じ括弧として数える。中身が型の形かどうかは、確定後に parse_type
// が検証する
static bool ctor_typeargs_ahead(Token* ident) {
    if (!find_class(ident->str, ident->len)) {
        return false;
    }
    if (ident_is_value_call(ident)) {
        return false;
    }
    Token* t = token;
    if (!sym_is(t, "<")) {
        return false;
    }
    int depth = 1;
    for (t = t->next; t && t->kind != TK_EOF; t = t->next) {
        if (sym_is(t, "<")) {
            depth++;
        } else if (sym_is(t, ">")) {
            depth--;
        } else if (sym_is(t, ">>")) {
            depth -= 2;
        } else if (sym_is(t, ">>>")) {
            depth -= 3;
        } else {
            continue;
        }
        if (depth == 0) {
            return sym_is(t->next, "(");
        }
        if (depth < 0) {
            return false;
        }
    }
    return false;
}

// 型を引数に渡す構築 `Deque(型)` が続くかの先読み。
//トークン列だけを見て判定し、消費はしない。対象は
// prelude の Deque だけで、変数に隠れている名前は値として
// 扱う。引数がちょうど1つの型として読み飛ばせて、直後が `)` の
// 場合だけ確定する。ただし、その型が単独の識別子で、変数として
// 解決される場合は式として扱う（ファクトリを収めた変数を渡す形を
// 壊さないため。型と変数の優先順位は create_ident_node と同じく
// 変数が勝つ）
static bool typearg_ctor_ahead(Token* ident) {
    Class* ctor_klass = find_class(ident->str, ident->len);
    if (!ctor_klass || !class_has_lang(ctor_klass, "deque")) {
        return false;
    }
    if (ident_is_value_call(ident)) {
        return false;
    }
    if (!sym_is(token, "(")) {
        return false;
    }
    Token* arg = token->next;
    Token* after = scan_type(arg);
    if (!after || !sym_is(after, ")")) {
        return false;
    }
    if (arg->kind == TK_IDENT && after == arg->next && ident_is_value_call(arg)) {
        return false;
    }
    return true;
}

// 型の名前としてあり得るか（注釈かどうかの見分け専用。意味の検証は
// 注釈として確定してから parse_type が行う）
static bool type_name_known(Token* t) {
    if (t->len == 3 && !memcmp(t->str, "int", 3)) {
        return true;
    }
    if (t->len == 3 && !memcmp(t->str, "inf", 3)) {
        return true;
    }
    if (t->len == 5 && !memcmp(t->str, "float", 5)) {
        return true;
    }
    if (find_class(t->str, t->len)) {
        return true;
    }
    return tparam_index(t) >= 0 || find_type_alias(t->str, t->len) != NULL;
}

// `in<型>(` の型指定が続くかの先読み。比較の `in < x` と区別する
// ため、`<` の直後が型の名前で始まり、同じ行の対応する `>` まで型に
// 現れる字句だけが並ぶ場合に限る
static bool input_type_ahead(void) {
    if (!sym_is(token, "<")) {
        return false;
    }
    Token* head = token->next;
    while (head && (sym_is(head, "[") || sym_is(head, "("))) {
        head = head->next;
    }
    if (!head || head->kind != TK_IDENT) {
        return false;
    }
    if (!type_name_known(head)) {
        // `in<未定義の名前>` で式が終わる形は比較にならないので、型と
        // して読み、未定義の型のエラーにする
        Token* close = head == token->next ? head->next : NULL;
        Token* after = close && sym_is(close, ">") ? close->next : NULL;
        return after && (after->kind == TK_EOF || after->line != close->line);
    }
    int depth = 1;
    for (Token* t = token->next; t && t->kind != TK_EOF && t->line == token->line; t = t->next) {
        if (sym_is(t, "<")) {
            depth++;
        } else if (sym_is(t, ">")) {
            depth--;
        } else if (sym_is(t, ">>")) {
            depth -= 2;
        } else if (sym_is(t, ">>>")) {
            depth -= 3;
        } else if (t->kind == TK_IDENT ? !type_name_known(t)
                : t->kind != TK_NUM && !sym_is(t, "[") && !sym_is(t, "]")
                    && !sym_is(t, "(") && !sym_is(t, ")") && !sym_is(t, ",")) {
            return false;
        }
        if (depth <= 0) {
            return depth == 0;
        }
    }
    return false;
}

// トークン列だけを見て型を1つ読み飛ばし、直後のトークンを返す。
// 型の形でなければ NULL。parse_type は破壊的（`>>` の書き換えや
// エラーでの終了）なので、試し読みには使えない。型引数の中身は
// 括弧の対応だけを見て読み飛ばす
static Token* scan_type_tok(Token* t, bool allow_void, bool allow_char) {
    if (!t || t->kind == TK_EOF) {
        return NULL;
    }
    if (t->kind == TK_KEYWORD && t->keyword == KW_FN) {
        t = t->next;
        if (!sym_is(t, "(")) {
            return NULL;
        }
        t = t->next;
        if (!sym_is(t, ")")) {
            while (true) {
                t = scan_type_tok(t, false, false);
                if (!t) {
                    return NULL;
                }
                if (sym_is(t, ",")) {
                    t = t->next;
                    continue;
                }
                break;
            }
        }
        if (!sym_is(t, ")")) {
            return NULL;
        }
        t = t->next;
        if (!sym_is(t, "->")) {
            return NULL;
        }
        return scan_type_tok(t->next, true, false);
    }
    if (sym_is(t, "[")) {
        t = scan_type_tok(t->next, false, true);
        if (!t || !sym_is(t, "]")) {
            return NULL;
        }
        return t->next;
    }
    if (sym_is(t, "(")) {
        t = t->next;
        if (sym_is(t, ")")) {
            return NULL;
        }
        while (true) {
            t = scan_type_tok(t, false, false);
            if (!t) {
                return NULL;
            }
            if (sym_is(t, ",")) {
                t = t->next;
                if (sym_is(t, ")")) {
                    break;
                }
                continue;
            }
            break;
        }
        if (!sym_is(t, ")")) {
            return NULL;
        }
        return t->next;
    }
    if (t->kind != TK_IDENT) {
        return NULL;
    }
    if (allow_void && t->len == 4 && !memcmp(t->str, "void", 4)) {
        return t->next;
    }
    if (allow_char && t->len == 4 && !memcmp(t->str, "char", 4)) {
        return t->next;
    }
    if (!type_name_known(t)) {
        return NULL;
    }
    t = t->next;
    if (sym_is(t, "<")) {
        int depth = 0;
        while (t && t->kind != TK_EOF) {
            if (sym_is(t, "<")) {
                depth++;
                t = t->next;
            } else if (sym_is(t, ">")) {
                depth--;
                t = t->next;
                if (depth == 0) {
                    return t;
                }
            } else if (sym_is(t, ">>")) {
                depth -= 2;
                t = t->next;
                if (depth == 0) {
                    return t;
                }
                if (depth < 0) {
                    return NULL;
                }
            } else if (sym_is(t, ">>>")) {
                depth -= 3;
                t = t->next;
                if (depth == 0) {
                    return t;
                }
                if (depth < 0) {
                    return NULL;
                }
            } else {
                t = t->next;
            }
        }
        return NULL;
    }
    return t;
}

static Token* scan_type(Token* t) {
    return scan_type_tok(t, false, false);
}

Token* scan_return_type_tok(Token* t) {
    return scan_type_tok(t, true, false);
}

// 現在のトークンの `:` が型注釈のものか。suite の `:` と競合する
// 位置（suppress_anno）でのみ使う。`:` の後ろに「型 = 」が続く
// 場合だけ注釈とみなす。型の名前が実在することも条件にするため、
// suite の最初の文が `名前 = ...` という代入でも、その名前が
// 型でなければ注釈と誤認しない
static bool annotation_ahead() {
    if (!sym_is(token, ":")) {
        return false;
    }
    Token* after = scan_type(token->next);
    return after && sym_is(after, "=");
}

// 分解代入の対象グループの先読み。現在のトークンが
// `(` のとき、対応する `)` の直後が `=` か `,` なら、Pos リテラル
// ではなく対象グループとして読む。括弧の対応だけを数える（文字列や
// f-string は1トークンなので、中の括弧が混ざることはない）
static bool target_group_ahead() {
    if (!sym_is(token, "(")) {
        return false;
    }
    int depth = 0;
    for (Token* t = token; t && t->kind != TK_EOF; t = t->next) {
        if (sym_is(t, "(")) {
            depth++;
        } else if (sym_is(t, ")")) {
            depth--;
            if (depth == 0) {
                Token* after = t->next;
                return after && (sym_is(after, "=") || sym_is(after, ","));
            }
        }
    }
    return false;
}

// 代入先を1つ読む。`(` で始まる場合は対象グループ
// （ND_TGROUP）として再帰的に読み、要素が1つだけならグループに
// せずその要素自身を返す。committed は「対象の文脈が確定している」
// 印（グループの中と、多重代入の2つ目以降の対象）で、この場合は
// 先読みなしで `(` をグループとして読む。それ以外は従来どおり
// range() に委ねる（Pos リテラル等の値の形を壊さないため、
// suppress_multi の間もグループにはしない）
static Node* parse_target(bool committed) {
    if (!suppress_multi && sym_is(token, "(")
            && (committed || target_group_ahead())) {
        Token* open = token;
        consume("(");
        Node* group = create_node(ND_TGROUP);
        group->tok = open;
        Node head;
        head.next = NULL;
        Node* tail = &head;
        int count = 0;
        for (;;) {
            Node* child = parse_target(true);
            tail->next = child;
            tail = child;
            count++;
            if (!consume(",")) {
                break;
            }
        }
        expect(")");
        if (count == 1) {
            Node* only = head.next;
            only->next = NULL;
            return only;
        }
        group->body = head.next;
        return group;
    }
    return range();
}

// 多重代入の対象並びへ bind_target_node を再帰的に適用する
// （グループの中の葉にも、従来の平坦な対象と同じ束縛化を行う）
static void bind_multi_targets(Node* t) {
    for (; t; t = t->next) {
        if (t->kind == ND_TGROUP) {
            bind_multi_targets(t->body);
            continue;
        }
        Node* bound = bind_assign_target(t);
        if (bound != t) {
            Node* saved_next = t->next;
            *t = *bound;
            t->next = saved_next;
        }
    }
}


// プレースホルダラムダの先読み。現在のスロット（引数・
// 代入の右辺・return の値・リテラルの要素など、assign() が読む式
// ひとつ分）の最上位に、未束縛の `_` / `_1` .. `_6` が現れるかを
// トークン列だけで判定する。現れれば式全体がラムダになり、引数の
// 個数は現れた最大の番号（`_` は1）になる。
// 取り込み範囲の規則:
//   - 括弧・角括弧・波括弧の中は別のスロットとして扱い、その中の
//     プレースホルダは外側のラムダ化を引き起こさない（内側の
//     スロットでそれぞれラムダ化される）。ただし外側がラムダ化
//     される場合は、内側の同名は引数として束縛済みなので、
//     `a[_1] + _2` のように内側でも引数を参照できる
//   - 代入を含むスロット（`x = _ * 2`）は外側ではラムダ化せず、
//     右辺のスロットでラムダ化する。`_ = 5` のようなプレース
//     ホルダ名への代入は従来どおり通常の変数の束縛
//   - 既に束縛されている `_` / `_1` などは通常の変数として扱い、
//     ラムダ化しない。束縛済みと未束縛が混ざる場合は曖昧なので
//     エラーで案内する。束縛済みの検出は括弧・添字・呼び出し引数・
//     f-string 補間の中（ネストした式）も対象にする。外側がラムダ化
//     されると内側の同名は引数に覆われ、束縛済み変数への参照に
//     ならないため
//   - メンバー名（`a._1`）はプレースホルダではない
//   - 名前つきラムダで始まるスロットはそのラムダとして読む
static int placeholder_index(Token* t) {
    if (!t || t->kind != TK_IDENT || t->len < 1 || t->len > 2 || t->str[0] != '_') {
        return 0;
    }
    if (t->len == 1) {
        return 1;
    }
    if (t->str[1] >= '1' && t->str[1] <= '6') {
        return t->str[1] - '0';
    }
    return 0;
}

static bool placeholder_like_invalid(Token* t) {
    return t && t->kind == TK_IDENT && t->len == 2 && t->str[0] == '_'
        && t->str[1] >= '0' && t->str[1] <= '9'
        && placeholder_index(t) == 0;
}

// f-string 補間の式部 [es, q) の中に、束縛済みのプレースホルダ名
// （`_` / `_1` .. `_6`）への参照があるかを探す。見つかれば out に
// その位置を指す偽トークンを入れて真を返す。文字列リテラルと
// 入れ子の f-string のリテラル部、メンバー名（`a._1`）は対象外
static bool fstr_bound_placeholder(Token* ftok, Token* out);

static bool fstr_expr_bound_placeholder(char* es, char* q, Token* out) {
    char* p = es;
    while (p < q) {
        if (fstr_at_literal(p, es)) {
            char* np = fstr_skip_literal(p);
            if (p[0] == 'f' && (p[1] == '"' || p[1] == '\'')) {
                Token nested = {};
                nested.kind = TK_FSTR;
                nested.str = p;
                nested.len = np - p;
                if (fstr_bound_placeholder(&nested, out)) {
                    return true;
                }
            }
            p = np;
            continue;
        }
        if ('0' <= *p && *p <= '9') {
            // 数値リテラルの中の `_1`（桁区切り）を識別子と誤認しない
            while (p < q && (('a' <= *p && *p <= 'z') || ('A' <= *p && *p <= 'Z')
                    || ('0' <= *p && *p <= '9') || *p == '_')) {
                p++;
            }
            continue;
        }
        if (('a' <= *p && *p <= 'z') || ('A' <= *p && *p <= 'Z') || *p == '_') {
            char* start = p;
            while (p < q && (('a' <= *p && *p <= 'z') || ('A' <= *p && *p <= 'Z')
                    || ('0' <= *p && *p <= '9') || *p == '_')) {
                p++;
            }
            int len = p - start;
            bool placeholder = (len == 1 && start[0] == '_')
                || (len == 2 && start[0] == '_' && '1' <= start[1] && start[1] <= '6');
            if (placeholder) {
                char* prev = start;
                while (prev > es && (prev[-1] == ' ' || prev[-1] == '\t')) {
                    prev--;
                }
                bool member = prev > es && prev[-1] == '.'
                    && !(prev - 1 > es && prev[-2] == '.');
                if (!member) {
                    Token fake = {};
                    fake.kind = TK_IDENT;
                    fake.str = start;
                    fake.len = len;
                    if (ident_is_bound(&fake)) {
                        *out = fake;
                        return true;
                    }
                }
            }
            continue;
        }
        p++;
    }
    return false;
}

static bool fstr_bound_placeholder(Token* ftok, Token* out) {
    char* raw = ftok->str;
    char* inner = raw + 2;
    char* inner_end = raw + ftok->len - 1;
    char* p = inner;
    while (p < inner_end) {
        if (p[0] == '\\') {
            p += 2;
            continue;
        }
        if (p[0] == '{') {
            char* es = p + 1;
            char* q = es;
            while (true) {
                if (fstr_at_literal(q, es)) {
                    q = fstr_skip_literal(q);
                    continue;
                }
                if (*q == '}') {
                    break;
                }
                q++;
            }
            if (fstr_expr_bound_placeholder(es, q, out)) {
                return true;
            }
            p = q + 1;
            continue;
        }
        p++;
    }
    return false;
}

static bool token_ends_value(Token* t) {
    if (!t) {
        return false;
    }
    if (t->kind == TK_IDENT || t->kind == TK_NUM || t->kind == TK_STR) {
        return true;
    }
    return sym_is(t, ")") || sym_is(t, "]") || sym_is(t, "}");
}

static bool is_assign_op_token(Token* t) {
    return sym_is(t, ":=") || sym_is(t, "=") || sym_is(t, "+=") || sym_is(t, "-=")
        || sym_is(t, "*=") || sym_is(t, "**=") || sym_is(t, "/=")
        || sym_is(t, "//=") || sym_is(t, "/^=") || sym_is(t, "%=")
        || sym_is(t, "&=") || sym_is(t, "|=") || sym_is(t, "^=")
        || sym_is(t, "<<=") || sym_is(t, ">>=");
}

// 旧ラムダとして解釈されていた先頭だけを診断する。
static void reject_old_arrow_lambda(void) {
    Token* arrow = token;
    if (arrow->kind == TK_IDENT) {
        if (!sym_is(arrow->next, "->") || ident_is_bound(arrow)) {
            return;
        }
        arrow = arrow->next;
    } else if (sym_is(arrow, "(")) {
        arrow = arrow->next;
        if (!sym_is(arrow, ")")) {
            do {
                if (arrow->kind != TK_IDENT) {
                    return;
                }
                arrow = arrow->next;
                if (!sym_is(arrow, ",")) {
                    break;
                }
                arrow = arrow->next;
            } while (true);
        }
        if (!sym_is(arrow, ")")) {
            return;
        }
        arrow = arrow->next;
    } else {
        return;
    }
    if (sym_is(arrow, "->")) {
        error_at(token_start(arrow), token_end(arrow),
            "旧形式の矢印ラムダは廃止されました。`->`を`=>`に書き換えてください");
    }
}

static bool placeholder_ahead(int* arity_out) {
    if (suppress_placeholder) {
        return false;
    }
    if (token->kind == TK_KEYWORD && token->keyword == KW_FN) {
        return false;
    }
    // 複数代入の対象リスト先頭の破棄 `_, y = ...` と、型注釈つき
    // 束縛の対象 `_: int = ...` はプレースホルダではない。引数や
    // リテラル要素のスロット（suppress_multi）では `_,` は
    // プレースホルダ単独の引数としてラムダ化する
    if (!suppress_multi && placeholder_index(token) > 0 && token->next
            && (sym_is(token->next, ",") || sym_is(token->next, ":"))) {
        return false;
    }
    int depth = 0;
    int max_index = 0;
    bool saw = false;
    bool conditional = false;
    Token* bound_tok = NULL;
    Token bound_fake = {};
    Token* invalid_tok = NULL;
    Token* prev = NULL;
    for (Token* t = token; t && t->kind != TK_EOF; t = t->next) {
        if (depth == 0) {
            // 文の終わり（改行）でスロットは終わる。演算子の後など
            // 式が未完の位置では改行をまたいで続く
            if (prev && t->line > prev->line && token_ends_value(prev)) {
                break;
            }
            if (sym_is(t, ",") || sym_is(t, ")") || sym_is(t, "]")
                    || sym_is(t, "}") || sym_is(t, ";") || sym_is(t, ":")) {
                break;
            }
            if (t->kind == TK_KEYWORD) {
                if (t->keyword == KW_FOR || t->keyword == KW_ELIF
                        || (t->keyword == KW_IF && expr_depth == comp_filter_depth)
                        || (t->keyword == KW_ELSE && !conditional)) {
                    break;
                }
                if (t->keyword == KW_IF) {
                    conditional = true;
                } else if (t->keyword == KW_ELSE) {
                    conditional = false;
                }
            }
            // 代入を含むスロットは外側でラムダ化しない（右辺でする）
            if (is_assign_op_token(t)) {
                return false;
            }
        }
        if (sym_is(t, "(") || sym_is(t, "[") || sym_is(t, "{")) {
            depth++;
        } else if (sym_is(t, ")") || sym_is(t, "]") || sym_is(t, "}")) {
            if (depth == 0) {
                break;
            }
            depth--;
        } else if (!sym_is(prev, ".")) {
            // 未束縛プレースホルダによるラムダ化は最上位だけが引き
            // 起こすが、束縛済み名との混在はネストした式の中でも
            // 検出する（外側がラムダ化されると内側の同名は引数に
            // 覆われてしまうため）。範囲外番号（`_7` 等）の診断は
            // 従来どおり最上位だけ（内包表記のループ変数など、
            // 内側で束縛される名前を誤認しないため）
            if (t->kind == TK_FSTR && !bound_tok
                    && fstr_bound_placeholder(t, &bound_fake)) {
                bound_tok = &bound_fake;
            }
            int index = placeholder_index(t);
            if (index > 0) {
                if (ident_is_bound(t)) {
                    if (!bound_tok) {
                        bound_tok = t;
                    }
                } else if (depth == 0) {
                    saw = true;
                    if (index > max_index) {
                        max_index = index;
                    }
                }
            } else if (depth == 0 && placeholder_like_invalid(t) && !ident_is_bound(t)) {
                if (!invalid_tok) {
                    invalid_tok = t;
                }
            }
        }
        prev = t;
    }
    if (invalid_tok && (saw || !bound_tok)) {
        error_at(token_start(invalid_tok), token_end(invalid_tok),
                "プレースホルダは`_`と`_1`から`_6`までです（`%.*s`は使えません）",
                invalid_tok->len, invalid_tok->str);
    }
    if (!saw) {
        return false;
    }
    if (bound_tok) {
        error_at(token_start(bound_tok), token_end(bound_tok),
                "変数`%.*s`とプレースホルダが混ざっています（プレースホルダラムダの中では`_` / `_1` .. `_6`は引数を指すため、同名の変数は名前を変えてください）",
                bound_tok->len, bound_tok->str);
    }
    *arity_out = max_index;
    return true;
}

// ラムダ式本体で `,` の後ろに `=` が続く複数代入の形か
static bool comma_assign_ahead() {
    int depth = 0;
    Token* prev = NULL;
    for (Token* t = token; t && t->kind != TK_EOF; t = t->next) {
        if (depth == 0) {
            if (prev && t->line > prev->line && token_ends_value(prev)) {
                return false;
            }
            if (sym_is(t, ";") || sym_is(t, ")") || sym_is(t, "]") || sym_is(t, "}")) {
                return false;
            }
            if (sym_is(t, "=")) {
                return true;
            }
        }
        if (sym_is(t, "(") || sym_is(t, "[") || sym_is(t, "{")) {
            depth++;
        } else if (sym_is(t, ")") || sym_is(t, "]") || sym_is(t, "}")) {
            if (depth == 0) {
                return false;
            }
            depth--;
        }
        prev = t;
    }
    return false;
}

// `=>` 式ラムダの本体を読む。入れ子は右結合（`x => y => x + y`）で、
// スイート本体の文脈（suite_lambda_ctx）は入れ子の末尾へ引き継ぐ。
// 代入式を直接本体に置く形（`x => y = x` 等）は括弧を要求して案内する
// （`x => (y = x)` は括弧式の中で assign() を通るため許可される）
Node* parse_fat_lambda_body_expr() {
    if (lambda_fat_arrow_ahead()) {
        return parse_fat_lambda(token);
    }
    reject_old_arrow_lambda();
    int saved_suite = suite_lambda_ctx;
    int placeholder_arity = 0;
    if (placeholder_ahead(&placeholder_arity)) {
        suite_lambda_ctx = SUITE_CTX_NONE;
        Node* r = parse_placeholder_lambda(placeholder_arity, token);
        suite_lambda_ctx = saved_suite;
        return r;
    }
    suite_lambda_ctx = SUITE_CTX_NONE;
    Node* node = conditional_tail(range());
    suite_lambda_ctx = saved_suite;
    if (!at_expr_line_break()) {
        if (is_assign_op_token(token) || annotation_ahead()
                || (!suppress_multi && sym_is(token, ",") && comma_assign_ahead())) {
            error_at(token_start(token), token_end(token),
                "ラムダの式本体で代入式を使う場合は括弧で囲んでください（例: `x => (y = x)`）");
        }
        if (sym_is(token, "->") || sym_is(token, "<-")) {
            error_at(token_start(token), token_end(token),
                "ラムダの式本体で矢印演算子（`->` / `<-`）を使う場合は括弧で囲んでください（例: `x => (y <- x)`）");
        }
    }
    return node;
}

static Node* assign();

// 右辺を先に解析し、同名参照を外側の束縛へ解決してから宣言する。
static Node* parse_declaration(Token* name, bool inferred, int suite) {
    Node* node = create_node(ND_ASSIGN);
    node->tok = name;
    LVar* current = find_block_var(name);
    if (!inferred) {
        node->anno = parse_type();
        expect("=");
        // 型付きの関数値の自己捕捉は、従来どおり初期化前の捕捉として診断する。
        if (node->anno->kind == TY_FUNC && !ident_is_bound(name)) {
            node->left_child = declare_var(name, current);
        }
    }
    suite_lambda_ctx = suite;
    node->right_child = assign();
    suite_lambda_ctx = SUITE_CTX_NONE;
    if (!node->left_child) {
        node->left_child = declare_var(name, current);
    }
    return node;
}

static Node* assign_impl(bool statement) {
    int saved_suite = suite_lambda_ctx;
    if (lambda_fat_arrow_ahead()) {
        return parse_fat_lambda(token);
    }
    reject_old_arrow_lambda();
    int placeholder_arity = 0;
    if (placeholder_ahead(&placeholder_arity)) {
        suite_lambda_ctx = SUITE_CTX_NONE;
        Node* r = parse_placeholder_lambda(placeholder_arity, token);
        suite_lambda_ctx = saved_suite;
        return r;
    }
    suite_lambda_ctx = SUITE_CTX_NONE;
    Token* first_token = token;
    if (first_token->kind == TK_IDENT && first_token->line == first_token->next->line) {
        token = first_token->next;
        bool inferred = consume(":=");
        if (inferred || (suppress_anno ? annotation_ahead() && consume(":") : consume(":"))) {
            Node* decl = parse_declaration(first_token, inferred, saved_suite);
            suite_lambda_ctx = saved_suite;
            return decl;
        }
        token = first_token;
    }
    Node* node = parse_target(false);
    if (node->kind != ND_TGROUP) {
        node = conditional_tail(node);
    }
    Token* error_token = token;
    if (!at_expr_line_break() && (sym_is(token, "<=>") || sym_is(token, "<->"))) {
        Token* op = token;
        token = token->next;
        Node* rhs = range();
        if (!statement) {
            error_at(token_start(op), token_end(op),
                     "`%.*s`は文にだけ使えます（式には使えません）", op->len, op->str);
            suite_lambda_ctx = saved_suite;
            return node;
        }
        if (!at_expr_line_break() && (sym_is(token, "<=>") || sym_is(token, "<->"))) {
            error_at(token_start(token), token_end(token), "交換文の対象は2つだけです");
        }
        Node* exchange = create_node(ND_EXCHANGE);
        exchange->tok = op;
        exchange->val = sym_is(op, "<=>");
        exchange->left_child = node;
        exchange->right_child = rhs;
        suite_lambda_ctx = saved_suite;
        return exchange;
    }
    // 対象グループの後には `,` か `=` しか続かない。
    // 矢印や型注釈などの単独代入の形とは組み合わせない
    if (node->kind == ND_TGROUP && !sym_is(token, ",") && !sym_is(token, "=")) {
        suite_lambda_ctx = saved_suite;
        error_at(token_start(first_token), token_end(token), "対象グループの後には`,`か`=`が必要です");
    }
    // 矢印演算子: 代入に準ずる低い優先順位で、右側は完全な式を
    // 取る。型による解決（dunder 呼び出し・代入・int の比較）は typecheck
    // で行う。代入先になり得る側は、通常の代入文と同じく bind_target_node
    // を通す（関数名と同名なら新しい変数への束縛として扱う）
    if (node->kind != ND_TGROUP && !at_expr_line_break()) {
        Token* arrow_tok = token;
        bool is_left_arrow = consume("<-");
        bool is_right_arrow = !is_left_arrow && consume("->");
        if (is_left_arrow || is_right_arrow) {
            Node* anode = create_node(is_left_arrow ? ND_ARROW_L : ND_ARROW_R);
            anode->tok = arrow_tok;
            anode->left_child = is_left_arrow ? bind_target_node(node) : node;
            bool saved = suppress_multi;
            suppress_multi = true;
            Node* rhs = assign();
            suppress_multi = saved;
            anode->right_child = is_right_arrow ? bind_target_node(rhs) : rhs;
            suite_lambda_ctx = saved_suite;
            return anode;
        }
    }
    // 行頭の `,` は複数代入の続きではない（呼び出し引数の中の `=>:` 本体の
    // 後に、次の引数が `,` で続く形のため）。深さ0の行頭の `,` は元々書けない
    if (!suppress_multi && ((token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == ','
                && !at_expr_line_break())
            || (node->kind == ND_TGROUP && sym_is(token, "=")))) {
        // 複数代入: a, b = 値, 値。値は全部評価してから一時置き場経由で代入する
        // 対象にはグループ（分解代入）も混ぜられる
        Node* targets = node;
        Node* targets_tail = node;
        int ntargets = 1;
        bool has_group = node->kind == ND_TGROUP;
        while (consume(",")) {
            targets_tail->next = parse_target(true);
            targets_tail = targets_tail->next;
            if (targets_tail->kind == ND_TGROUP) {
                has_group = true;
            }
            ntargets++;
        }
        expect("=");
        bool saved = suppress_multi;
        suppress_multi = true;
        Node* values = assign();
        Node* values_tail = values;
        int nvalues = 1;
        while (consume(",")) {
            values_tail->next = assign();
            values_tail = values_tail->next;
            nvalues++;
        }
        suppress_multi = saved;
        // 値を読んでから代入先を束縛する（`a, b = b, a` の右辺は外の変数を読む）
        bind_multi_targets(targets);
        bool repeat_input = !has_group && nvalues == 1 && values->kind == ND_INPUT
            && !values->args && values->val != 2 && ntargets > 1
            && !(values->ctor_targ_count && input_type_unpacks(values->ctor_targs[0]));
        if (repeat_input) {
            nvalues = ntargets;
        }
        // 値が1個で対象が2個以上の場合は、分解代入に
        // なるかどうかが値の型で決まるため、個数の確定は型検査へ
        // 遅らせる。それ以外の不一致は従来どおりここでエラーにする
        if (ntargets != nvalues && !(nvalues == 1 && ntargets >= 2)) {
            suite_lambda_ctx = saved_suite;
            error_at(token_start(first_token), token_end(first_token), "代入先と値の個数が一致しません（代入先%d個、値%d個）", ntargets, nvalues);
        }
        Node* multi = create_node(repeat_input ? ND_MULTI_INPUT : ND_MULTIASSIGN);
        multi->tok = first_token;
        multi->body = targets;
        multi->args = values;
        multi->array_len = nvalues;
        for (int i = 0; i < nvalues; i++) {
            register_any();
            if (i == 0) {
                multi->offset = locals->offset;
            }
        }
        // Drop: 束縛対象の古い値を束縛前に退避する
        // 隠しスロット。一時スロットの直後に値の個数だけ確保する
        for (int i = 0; i < nvalues; i++) {
            register_any();
            if (i == 0) {
                multi->save_offset = locals->offset;
            }
        }
        suite_lambda_ctx = saved_suite;
        return multi;
    }
    bool inferred = consume(":=");
    if (inferred || (suppress_anno ? annotation_ahead() && consume(":") : consume(":"))) {
        if (!node->tok || (node->kind != ND_LVAR && node->kind != ND_GVAR
                && node->kind != ND_CAPVAR && node->kind != ND_FUNCREF)) {
            error_at(token_start(error_token), token_end(error_token),
                     inferred ? "`:=`の左辺には変数名が必要です" : "型注釈は変数にだけ付けられます");
        }
        node = parse_declaration(node->tok, inferred, saved_suite);
    } else if (consume("=")) {
        Node* assign_node = create_node(ND_ASSIGN);
        assign_node->tok = node->tok;
        bool outer = target_is_outer(node);
        if (!outer) {
            assign_node->left_child = bind_assign_target(node);
        }
        suite_lambda_ctx = saved_suite;
        assign_node->right_child = assign();
        suite_lambda_ctx = SUITE_CTX_NONE;
        if (outer) {
            assign_node->left_child = bind_assign_target(node);
        }
        node = assign_node;
    } else if (consume("+=")) {
        Node* assign_node = create_node(ND_OPASSIGN);
        // 対象の動的な部分（オブジェクト・添え字）を1回だけ評価する
        // ための一時スロットを2つ確保しておく（使うかどうかは
        // typecheck の check_assign が対象の形で決める）
        register_any();
        assign_node->offset = locals->offset;
        register_any();
        assign_node->op.binop = OP_ADD;
        assign_node->tok = node->tok;
        assign_node->left_child = node;
        assign_node->right_child = assign();
        node = assign_node;
    } else if (consume("-=")) {
        Node* assign_node = create_node(ND_OPASSIGN);
        // 対象の動的な部分（オブジェクト・添え字）を1回だけ評価する
        // ための一時スロットを2つ確保しておく（使うかどうかは
        // typecheck の check_assign が対象の形で決める）
        register_any();
        assign_node->offset = locals->offset;
        register_any();
        assign_node->op.binop = OP_SUB;
        assign_node->tok = node->tok;
        assign_node->left_child = node;
        assign_node->right_child = assign();
        node = assign_node;
    } else if (consume("*=")) {
        Node* assign_node = create_node(ND_OPASSIGN);
        // 対象の動的な部分（オブジェクト・添え字）を1回だけ評価する
        // ための一時スロットを2つ確保しておく（使うかどうかは
        // typecheck の check_assign が対象の形で決める）
        register_any();
        assign_node->offset = locals->offset;
        register_any();
        assign_node->op.binop = OP_MUL;
        assign_node->tok = node->tok;
        assign_node->left_child = node;
        assign_node->right_child = assign();
        node = assign_node;
    } else if (consume("**=")) {
        // 冪乗の複合代入。他の複合代入と同じ仕組みに乗る
        Node* assign_node = create_node(ND_OPASSIGN);
        register_any();
        assign_node->offset = locals->offset;
        register_any();
        assign_node->op.binop = OP_POW;
        assign_node->tok = node->tok;
        assign_node->left_child = node;
        assign_node->right_child = assign();
        node = assign_node;
    } else if (consume("/=")) {
        Node* assign_node = create_node(ND_OPASSIGN);
        // 対象の動的な部分（オブジェクト・添え字）を1回だけ評価する
        // ための一時スロットを2つ確保しておく（使うかどうかは
        // typecheck の check_assign が対象の形で決める）
        register_any();
        assign_node->offset = locals->offset;
        register_any();
        assign_node->op.binop = OP_DIV;
        assign_node->tok = node->tok;
        assign_node->left_child = node;
        assign_node->right_child = assign();
        node = assign_node;
    } else if (consume("/^=")) {
        Node* assign_node = create_node(ND_OPASSIGN);
        register_any();
        assign_node->offset = locals->offset;
        register_any();
        assign_node->op.binop = OP_CEILDIV;
        assign_node->tok = node->tok;
        assign_node->left_child = node;
        assign_node->right_child = assign();
        node = assign_node;
    } else if (consume("//=")) {
        // 分数演算子の複合代入。他の複合代入と同じ仕組み
        // に乗り、脱糖後の二項演算（OP_FDIV）を型検査が frac の
        // `__div__` へ作り替える
        Node* assign_node = create_node(ND_OPASSIGN);
        register_any();
        assign_node->offset = locals->offset;
        register_any();
        assign_node->op.binop = OP_FDIV;
        assign_node->tok = node->tok;
        assign_node->left_child = node;
        assign_node->right_child = assign();
        node = assign_node;
    } else if (consume("%=")) {
        Node* assign_node = create_node(ND_OPASSIGN);
        // 対象の動的な部分（オブジェクト・添え字）を1回だけ評価する
        // ための一時スロットを2つ確保しておく（使うかどうかは
        // typecheck の check_assign が対象の形で決める）
        register_any();
        assign_node->offset = locals->offset;
        register_any();
        assign_node->op.binop = OP_MOD;
        assign_node->tok = node->tok;
        assign_node->left_child = node;
        assign_node->right_child = assign();
        node = assign_node;
    } else if (consume("&=")) {
        // ビット演算の複合代入。他の複合代入と同じ仕組み
        Node* assign_node = create_node(ND_OPASSIGN);
        register_any();
        assign_node->offset = locals->offset;
        register_any();
        assign_node->op.binop = OP_BITAND;
        assign_node->tok = node->tok;
        assign_node->left_child = node;
        assign_node->right_child = assign();
        node = assign_node;
    } else if (consume("|=")) {
        Node* assign_node = create_node(ND_OPASSIGN);
        register_any();
        assign_node->offset = locals->offset;
        register_any();
        assign_node->op.binop = OP_BITOR;
        assign_node->tok = node->tok;
        assign_node->left_child = node;
        assign_node->right_child = assign();
        node = assign_node;
    } else if (consume("^=")) {
        Node* assign_node = create_node(ND_OPASSIGN);
        register_any();
        assign_node->offset = locals->offset;
        register_any();
        assign_node->op.binop = OP_BITXOR;
        assign_node->tok = node->tok;
        assign_node->left_child = node;
        assign_node->right_child = assign();
        node = assign_node;
    } else if (consume("<<=")) {
        Node* assign_node = create_node(ND_OPASSIGN);
        register_any();
        assign_node->offset = locals->offset;
        register_any();
        assign_node->op.binop = OP_SHL;
        assign_node->tok = node->tok;
        assign_node->left_child = node;
        assign_node->right_child = assign();
        node = assign_node;
    } else if (consume(">>=")) {
        Node* assign_node = create_node(ND_OPASSIGN);
        register_any();
        assign_node->offset = locals->offset;
        register_any();
        assign_node->op.binop = OP_SHR;
        assign_node->tok = node->tok;
        assign_node->left_child = node;
        assign_node->right_child = assign();
        node = assign_node;
    }
    suite_lambda_ctx = saved_suite;
    return node;
}

static Node* assign() {
    return assign_impl(false);
}

Node* expr() {
    return assign();
}

Node* expr_list_item(void) {
    bool saved = suppress_multi;
    suppress_multi = true;
    Node* item = expr();
    suppress_multi = saved;
    return item;
}

Node* stmt_expr(void) {
    return assign_impl(true);
}

// 内包表記の先読み: `[` の内側の先頭からトークンをたどり、
// 内包表記ならループ変数のトークンを返し、通常のリテラルなら NULL を
// 返す。判定は括弧の深さ0の並びだけを見る。要素式の中に `for` や
// `@` は現れない（どちらも文の位置でしか使わない）ため、深さ0で
// `for` キーワード（正規形）か「識別子の直後の `@`」（糖衣形）が
// あれば内包表記の節の開始と決められ、`,` `;` `]` が先に来れば
// 通常のリテラルと決められる。あくまで候補と変数名の特定までで、
// 束縛と診断は実際のパース（parse_comprehension）が行う
// 内包表記の節の先読み結果。
// leaves は対象リストの葉のトークンを出現順に並べたもの。
// unpack は対象が単独の識別子でない（分解形）場合に真
typedef struct {
    bool sugar;
    bool unpack;
    Token** leaves;
    int nleaves;
} CompClause;

static void comp_clause_collect_leaves(CompClause* cc, Token* from, Token* to) {
    int cap = 0;
    for (Token* t = from; t && t != to; t = t->next) {
        if (t->kind != TK_IDENT) {
            continue;
        }
        if (cc->nleaves >= cap) {
            cap = cap ? cap * 2 : 8;
            cc->leaves = realloc(cc->leaves, cap * sizeof(Token*));
        }
        cc->leaves[cc->nleaves++] = t;
    }
}

static bool comprehension_clause_ahead(CompClause* cc) {
    memset(cc, 0, sizeof(*cc));
    int depth = 0;
    for (Token* t = token; t && t->kind != TK_EOF; t = t->next) {
        if (t->kind == TK_SYMBOL && t->len == 1) {
            char c = t->str[0];
            if (c == '[' || c == '(' || c == '{') {
                if (depth == 0 && c == '(') {
                    // グループ対象の糖衣形 `[要素式 (i, x)@対象]`
                    Token* end = scan_loop_target_list(t);
                    if (end && end->kind == TK_SYMBOL && end->len == 1
                            && end->str[0] == '@') {
                        cc->sugar = true;
                        cc->unpack = true;
                        comp_clause_collect_leaves(cc, t, end);
                        return true;
                    }
                }
                depth++;
                continue;
            }
            if (c == ']' || c == ')' || c == '}') {
                if (depth == 0) {
                    return false;
                }
                depth--;
                continue;
            }
            if (depth == 0 && (c == ',' || c == ';')) {
                return false;
            }
        }
        if (depth != 0) {
            continue;
        }
        if (t->kind == TK_KEYWORD && t->keyword == KW_FOR) {
            Token* end = scan_loop_target_list(t->next);
            if (!end) {
                return false;
            }
            cc->sugar = false;
            cc->unpack = !(t->next->kind == TK_IDENT && end == t->next->next);
            comp_clause_collect_leaves(cc, t->next, end);
            return cc->nleaves > 0;
        }
        if (t->kind == TK_IDENT) {
            // 糖衣形の節は対象リスト＋`@`。要素式の中の識別子は
            // 対象リストの形に続かないため、ここで決められる
            Token* end = scan_loop_target_list(t);
            if (end && end->kind == TK_SYMBOL && end->len == 1
                    && end->str[0] == '@') {
                cc->sugar = true;
                cc->unpack = !(end == t->next);
                comp_clause_collect_leaves(cc, t, end);
                return true;
            }
        }
    }
    return false;
}

// 内包表記: `[要素式 for 変数 in 対象 if 条件...]` と糖衣形
// `[要素式 変数@対象 if 条件...]` を読む。var_tok は先読みで特定した
// ループ変数、sugar は糖衣形かどうか。開き括弧は消費済みで、閉じ
// 括弧まで消費して ND_COMPREHENSION を返す。
// ループ変数は専用スロットに束縛し、内包表記の外からは見えない
// ようにする（外側の同名変数を壊さない）:
//  - 要素式を読む前に変数を登録する（要素式中の参照を束縛するため）
//  - 対象を読む間は変数を無名化する（対象は外側のスコープで評価
//    される。Python と同じ）。対象の中で同じ名前が暗黙に生まれた
//    場合はそちらも無名化し、条件の参照がループ変数へ解決される
//    ようにする
//  - 読み終えたら変数を無名化してスコープを閉じる（エントリ自体は
//    フレーム確保のためリストに残す）
// トップレベル文の中では、ループ変数をグローバルにしないため
// is_top_level を解析中だけ落とす（スロットは合成関数のフレームに
// 取る。解析後にフレーム使用量へ反映し直す）
static Node* parse_comprehension(CompClause* cc) {
    bool saved_top = is_top_level;
    is_top_level = false;
    bool saved_multi = suppress_multi;
    suppress_multi = true;

    // 葉を先に登録する（要素式中の参照を束縛するため）。`_` は
    // 捨て葉なので名前を付けない
    LVar** leaf_entries = calloc(cc->nleaves, sizeof(LVar*));
    int* leaf_offsets = calloc(cc->nleaves, sizeof(int));
    for (int i = 0; i < cc->nleaves; i++) {
        Token* lt = cc->leaves[i];
        if (lt->len == 1 && lt->str[0] == '_') {
            // 名前は束縛しないが、要素を受けるスロットは要る
            // （0 は保存した rbp の位置）
            register_any();
            leaf_offsets[i] = locals->offset;
            continue;
        }
        leaf_entries[i] = register_lvar(lt);
        leaf_offsets[i] = leaf_entries[i]->offset;
    }
    Node* elem = expr();

    Node* targets = NULL;
    if (cc->sugar) {
        if (cc->unpack) {
            targets = parse_loop_targets();
        } else {
            Token* v = consume_ident();
            if (!v) {
                error_at(token_start(token), token_end(token), "内包表記のループ変数が必要ですが、%s", token_found_text(token));
            }
            if (v->len != cc->leaves[0]->len || memcmp(v->str, cc->leaves[0]->str, v->len)) {
                error_at(token_start(v), token_end(v), "内包表記のループ変数は`%.*s`ですが、`%.*s`が見つかりました", cc->leaves[0]->len, cc->leaves[0]->str, v->len, v->str);
            }
        }
        expect("@");
    } else {
        if (!consume_keyword(KW_FOR)) {
            char* actual = token_text(token);
            if (actual) {
                error_at(token_start(token), token_end(token), "内包表記の`for`が必要ですが、%sが見つかりました", actual);
            } else {
                error_at(token_start(token), token_end(token), "内包表記の`for`が必要ですが、ファイルの末尾に達しました");
            }
        }
        if (cc->unpack) {
            targets = parse_loop_targets();
        } else {
            Token* v = consume_ident();
            if (!v) {
                error_at(token_start(token), token_end(token), "内包表記のループ変数が必要ですが、%s", token_found_text(token));
            }
            if (v->len != cc->leaves[0]->len || memcmp(v->str, cc->leaves[0]->str, v->len)) {
                error_at(token_start(v), token_end(v), "内包表記のループ変数は`%.*s`ですが、`%.*s`が見つかりました", cc->leaves[0]->len, cc->leaves[0]->str, v->len, v->str);
            }
        }
        if (!consume_keyword(KW_IN)) {
            char* actual = token_text(token);
            if (actual) {
                error_at(token_start(token), token_end(token), "内包表記の`in`が必要ですが、%sが見つかりました", actual);
            } else {
                error_at(token_start(token), token_end(token), "内包表記の`in`が必要ですが、ファイルの末尾に達しました");
            }
        }
    }
    if (targets) {
        // 節の葉が先読みの葉と一致することを確かめ、要素式の参照と
        // 同じスロットへ束縛する
        Node** clause_leaves = NULL;
        int nclause = 0;
        int clause_cap = 0;
        collect_loop_target_leaves(targets, &clause_leaves, &nclause, &clause_cap);
        if (nclause != cc->nleaves) {
            error_at(token_start(cc->leaves[0]), token_end(cc->leaves[0]),
                     "内包表記のループ分解の対象が要素式と一致しません");
        }
        for (int i = 0; i < nclause && i < cc->nleaves; i++) {
            Node* leaf = clause_leaves[i];
            if (leaf->len != cc->leaves[i]->len
                    || memcmp(leaf->name, cc->leaves[i]->str, leaf->len)) {
                error_at(token_start(leaf->tok), token_end(leaf->tok),
                         "内包表記のループ変数は`%.*s`ですが、`%.*s`が見つかりました",
                         cc->leaves[i]->len, cc->leaves[i]->str, leaf->len, leaf->name);
            }
            leaf->offset = leaf_offsets[i];
        }
        free(clause_leaves);
    }
    // 対象は外側のスコープで読む
    LVar* mark = locals;
    for (int i = 0; i < cc->nleaves; i++) {
        if (leaf_entries[i]) {
            leaf_entries[i]->name = NULL;
            leaf_entries[i]->len = 0;
        }
    }
    // 同じ深さの if はフィルターの開始。括弧内では条件式を読める。
    int saved_filter_depth = comp_filter_depth;
    comp_filter_depth = expr_depth;
    Node* iterable = expr();
    // 対象の解析中に葉と同じ名前が暗黙に生まれていたら、条件を
    // 読む間だけ無名化する（条件の参照が、対象で生まれた名前では
    // なくループ変数へ解決されるようにするため。対象側のノードは
    // オフセットで束縛済みなので影響しない）。閉じ括弧の後で名前
    // を戻し、対象で生まれた外側の変数として後から見えるように
    // する（同名の暗黙登録は最初の
    // 参照で作られ、以降はそれが見つかるため、実際には高々1件）
    // 退避先は件数に応じて伸ばす（固定長だと上限を超えた分が
    // 名前を失ったまま復元されず、以後の名前解決が壊れる）
    LVar** hidden = NULL;
    Token** hidden_toks = NULL;
    int nhidden = 0;
    int hidden_cap = 0;
    for (LVar* e = locals; e && e != mark; e = e->next) {
        if (!e->name) {
            continue;
        }
        for (int i = 0; i < cc->nleaves; i++) {
            Token* lt = cc->leaves[i];
            if (e->len == lt->len && !memcmp(e->name, lt->str, e->len)) {
                if (nhidden == hidden_cap) {
                    hidden_cap = hidden_cap ? hidden_cap * 2 : 8;
                    hidden = realloc(hidden, hidden_cap * sizeof(LVar*));
                    hidden_toks = realloc(hidden_toks, hidden_cap * sizeof(Token*));
                }
                hidden[nhidden] = e;
                hidden_toks[nhidden] = lt;
                nhidden++;
                e->name = NULL;
                e->len = 0;
                break;
            }
        }
    }
    for (int i = 0; i < cc->nleaves; i++) {
        if (leaf_entries[i]) {
            leaf_entries[i]->name = cc->leaves[i]->str;
            leaf_entries[i]->len = cc->leaves[i]->len;
        }
    }
    Node* conds = NULL;
    Node** cond_tail = &conds;
    while (consume_keyword(KW_IF)) {
        *cond_tail = expr();
        cond_tail = &(*cond_tail)->next;
    }
    comp_filter_depth = saved_filter_depth;
    if (token->kind == TK_KEYWORD && token->keyword == KW_FOR) {
        error_at(token_start(token), token_end(token), "内包表記の`for`節は1つだけです");
    }
    expect("]");
    for (int i = 0; i < nhidden; i++) {
        hidden[i]->name = hidden_toks[i]->str;
        hidden[i]->len = hidden_toks[i]->len;
    }
    free(hidden);
    free(hidden_toks);
    for (int i = 0; i < cc->nleaves; i++) {
        if (leaf_entries[i]) {
            leaf_entries[i]->name = NULL;
            leaf_entries[i]->len = 0;
        }
    }
    suppress_multi = saved_multi;
    is_top_level = saved_top;
    if (saved_top) {
        note_top_all_locals();
    }

    Node* node = create_node(ND_COMPREHENSION);
    node->init = iterable;
    node->right_child = elem;
    node->cond = conds;
    node->tok = cc->leaves[0];
    if (targets) {
        // 分解形: 要素は隠し変数で受け、型検査が
        // ループ本体の先頭へ分解代入を差し込む
        register_any();
        int hidden_off = locals->offset;
        Node* hidden = create_node(ND_LVAR);
        hidden->offset = hidden_off;
        hidden->tok = cc->leaves[0];
        node->left_child = hidden;
        node->unpack_stmt = reserve_loop_unpack(targets, hidden_off, cc->leaves[0]);
    } else {
        Node* var = create_node(ND_LVAR);
        var->name = cc->leaves[0]->str;
        var->len = cc->leaves[0]->len;
        var->offset = leaf_offsets[0];
        var->tok = cc->leaves[0];
        node->left_child = var;
    }
    register_any();
    node->offset = locals->offset;
    register_any();
    node->val = locals->offset;
    free(leaf_entries);
    free(leaf_offsets);
    return node;
}

static Node* array_literal() {
    Node* node;
    expr_depth++;
    int saved_suite = suite_lambda_ctx;
    suite_lambda_ctx = SUITE_CTX_NONE;
    if (consume("]")) {
        node = create_node(ND_ARRAY);
        register_array(0);
        node->array_len = 0;
        node->body = NULL;
        node->offset = locals->offset;
        suite_lambda_ctx = saved_suite;
        expr_depth--;
        return node;
    }
    CompClause cc;
    if (comprehension_clause_ahead(&cc)) {
        node = parse_comprehension(&cc);
        free(cc.leaves);
        suite_lambda_ctx = saved_suite;
        expr_depth--;
        return node;
    }
    bool saved = suppress_multi;
    suppress_multi = true;
    Node* first_expr = expr();
    if (consume(";")) {
        Token* len_tok = token;
        Node* len_expr = expr();
        // 長さがリテラルの負数ならコンパイルエラー。
        // 実行時に決まる負数は 0 に丸められる
        long lv;
        if (const_int_value(len_expr, &lv) && lv < 0) {
            error_at(token_start(len_tok), token_end(len_tok), "長さに負の数は指定できません");
        }
        node = create_node(ND_NEWARRAY);
        node->left_child = first_expr;
        node->right_child = len_expr;
    } else {
        node = create_node(ND_ARRAY);
        int array_len = 1;
        Node body;
        Node* cur = &body;
        cur->next = first_expr;
        cur = cur->next;
        while (consume(",")) {
            cur->next = expr();
            cur = cur->next;
            array_len++;
        }
        register_array(array_len);
        node->array_len = array_len;
        node->body = body.next;
        node->offset = locals->offset;
    }
    suppress_multi = saved;
    expect("]");
    suite_lambda_ctx = saved_suite;
    expr_depth--;
    return node;
}

// 型引数の閉じ括弧。入れ子（GBox<Pair<int, str>>）では >> と1トークンに
// なるため、>> の前半だけを消費して後半を > として残す。3重の入れ子
// （Deque<Deque<Deque<int>>>）では >>> と1トークンになるため、同じく1つだけ
// 消費して残り（>>）を次の閉じ括弧に回す
static void expect_type_end() {
    if (token->kind == TK_SYMBOL && token->len >= 2 && token->str[0] == '>' && token->str[1] == '>') {
        token->str++;
        token->len--;
        return;
    }
    expect(">");
}

// 型を読む本体。elem_head は「いま読む型の先頭が配列の要素位置か」。
//`char` は要素位置の先頭でだけ許されるため、この印を
// 正確に伝える: `[ T ]` の T の先頭にだけ立ち、T がさらに配列なら
// その要素にも伝わる。`fn(...)` の引数・戻り値や `Name<...>` の
// 型引数の内側には伝わらない（深さで判定すると `[fn() -> char]`
// のような形が漏れる）
//
// parsing_return_type は「いま読む型の先頭が関数の戻り値位置か」。
//`void` は戻り値位置の先頭でだけ許されるため、
// char の elem_head と同じ流儀で、先頭でだけ読み取り、内側の
// 再帰（配列要素・型引数・関数型の引数）には伝えない。関数型の
// 戻り値位置は戻り値位置そのものなので、そこでは立て直す
static bool parsing_return_type;
static Type* parse_type_head(bool elem_head);

// 解析中のクラスの型パラメータを指す型
static Type* tparam_type(Token* ident) {
    Type* var = calloc(1, sizeof(Type));
    var->kind = TY_VAR;
    var->name = ident->str;
    var->len = ident->len;
    return var;
}

void check_num_targ(Class* klass, int index, long val, Token* tok) {
    if (val >= klass->tparam_min[index] && val <= klass->tparam_max[index]) {
        return;
    }
    char msg[512];
    snprintf(msg, sizeof(msg), "クラス`%.*s`の型引数`%.*s`は%ldから%ldまでですが、%ldが指定されています",
             klass->len, klass->name, klass->tparam_lens[index], klass->tparams[index],
             klass->tparam_min[index], klass->tparam_max[index], val);
    if (tok) {
        error_at(token_start(tok), token_end(token->prev), "%s", msg);
    }
    error_plain("%s", msg);
}

// クラス klass の index 番目の型引数を読む。型と数値の
// どちらを書く位置かは、クラスの宣言が決める
static Type* parse_type_arg(Class* klass, int index) {
    bool known = index < klass->tparam_count && index < MAX_TPARAMS;
    Token* start = token;
    int plen = known ? klass->tparam_lens[index] : 0;
    char* pname = known ? klass->tparams[index] : NULL;
    if (known && klass->tparam_is_num[index]) {
        long val;
        if (consume_int_literal(&val)) {
            check_num_targ(klass, index, val, start);
            return num_type(val);
        }
        int param = token->kind == TK_IDENT ? tparam_index(token) : -1;
        if (param < 0 || !parsing_klass->tparam_is_num[param]) {
            error_at(token_start(start), token_end(start), "クラス`%.*s`の型引数`%.*s`には整数リテラルが必要ですが、%s", klass->len, klass->name, plen, pname, token_found_text(start));
        }
        token = token->next;
        return tparam_type(start);
    }
    long val;
    if (consume_int_literal(&val)) {
        if (known) {
            error_at(token_start(start), token_end(token->prev), "クラス`%.*s`の型引数`%.*s`には型が必要ですが、数値`%ld`が指定されています", klass->len, klass->name, plen, pname, val);
        }
        return num_type(val);
    }
    return parse_type_head(false);
}

static Type* parse_type_head(bool elem_head) {
    bool allow_void = parsing_return_type;
    parsing_return_type = false;
    if (token->kind == TK_KEYWORD && token->keyword == KW_FN) {
        token = token->next;
        expect("(");
        Type* params[MAX_PARAMS] = {};
        int nparams = 0;
        if (!consume(")")) {
            do {
                Type* pt = parse_type_head(false);
                if (nparams < MAX_PARAMS) {
                    params[nparams] = pt;
                }
                nparams++;
            } while (consume(","));
            expect(")");
        }
        if (nparams > MAX_PARAMS) {
            error_at(token_start(token), token_end(token), "関数型の引数は%d個までですが、%d個が指定されています", MAX_PARAMS, nparams);
        }
        expect("->");
        // 関数型の戻り値位置は戻り値位置そのもの
        parsing_return_type = true;
        Type* ret = parse_type_head(false);
        parsing_return_type = false;
        return func_type(params, nparams, ret);
    }
    if (consume("[")) {
        Type* elem = parse_type_head(true);
        expect("]");
        return array_type(elem);
    }
    if (consume("(")) {
        // タプル型: `(int, str)` の形。要素は値の型の
        // 位置として読む（char は要素になれない）。`(型)` の単独
        // 括弧は従来どおり括弧つきの型として扱い、`(型,)` は
        // 1要素タプルにする
        Type* elems[SPELL_TUPLE_MAX];
        int count = 0;
        bool tuple_form = false;
        do {
            Type* et = parse_type_head(false);
            if (count < SPELL_TUPLE_MAX) {
                elems[count] = et;
            }
            count++;
            if (consume(",")) {
                tuple_form = true;
            } else {
                break;
            }
        } while (!(token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == ')'));
        Token* close = token;
        expect(")");
        if (!tuple_form) {
            return elems[0];
        }
        if (count > SPELL_TUPLE_MAX) {
            error_at(token_start(close), token_end(close), "タプルの要素は%d個までですが、%d個が指定されています", SPELL_TUPLE_MAX, count);
        }
        return tuple_type(elems, count);
    }
    Token* ident = consume_ident();
    if (!ident) {
        if (token->kind == TK_EOF) {
            error_at(token_start(token), token_end(token), "型名が必要ですが、ファイルの末尾に達しました");
        }
        error_at(token_start(token), token_end(token), "型名が必要ですが、%s", token_found_text(token));
    }
    int tparam = tparam_index(ident);
    if (tparam >= 0) {
        if (!parsing_func && parsing_klass && parsing_klass->tparam_is_num[tparam]) {
            error_at(token_start(ident), token_end(ident), "数値の型パラメータ`%.*s`は型としては使えません", ident->len, ident->str);
        }
        return tparam_type(ident);
    }
    // `char` は値の型ではなく配列の要素の格納形式。
    // 配列の要素の位置以外で単独に書いたら位置つきエラーにする
    if (ident->len == 4 && !memcmp(ident->str, "char", 4)) {
        if (!elem_head) {
            error_at(token_start(ident), token_end(ident), "型`char`は単独では使えません。`[char]`のように配列の要素としてのみ使えます");
        }
        return &ty_char;
    }
    if (ident->len == 3 && !memcmp(ident->str, "i32", 3)) {
        if (!elem_head) {
            error_at(token_start(ident), token_end(ident), "型`i32`は単独では使えません。`[i32]`のように配列の要素としてのみ使えます");
        }
        return &ty_i32;
    }
    if (ident->len == 2 && !memcmp(ident->str, "u8", 2)) {
        if (!elem_head) {
            error_at(token_start(ident), token_end(ident), "型`u8`は単独では使えません。`[u8]`のように配列の要素としてのみ使えます");
        }
        return &ty_u8;
    }
    // `void` は値を返さない関数の戻り型。戻り値の位置
    // 以外（引数・変数・フィールド・要素型など）に書いたら、戻り値
    // 専用であることが分かる文言で位置つきエラーにする
    if (ident->len == 4 && !memcmp(ident->str, "void", 4)) {
        if (!allow_void) {
            error_at(token_start(ident), token_end(ident), "型`void`は関数の戻り値の位置にのみ書けます");
        }
        return &ty_void;
    }
    Type* anno = NULL;
    char* type_name[] = {
        "int",
        "inf",
        "float",
    };
    Type* types[] = {
        &ty_int,
        &ty_inf,
        &ty_float,
    };
    for (int i = 0; i < sizeof(type_name) / sizeof(type_name[0]); i++) {
        int len = strlen(type_name[i]);
        if (ident->len == len && !memcmp(ident->str, type_name[i], len)) {
            anno = types[i];
        }
    }
    if (!anno) {
        Class* klass = find_class(ident->str, ident->len);
        if (klass) {
            if (consume("<")) {
                Type* applied = calloc(1, sizeof(Type));
                applied->kind = TY_CLASS;
                applied->klass = klass;
                do {
                    Type* targ = parse_type_arg(klass, applied->targ_count);
                    if (applied->targ_count < MAX_TPARAMS) {
                        applied->targs[applied->targ_count] = targ;
                    }
                    applied->targ_count++;
                } while (consume(","));
                expect_type_end();
                if (applied->targ_count != klass->tparam_count) {
                    error_at(token_start(ident), token_end(ident), "クラス`%.*s`の型引数は%d個ですが、%d個が指定されています", klass->len, klass->name, klass->tparam_count, applied->targ_count);
                }
                return applied;
            }
            // 型注釈の Set は Set<int> の省略形。
            if (class_has_lang(klass, "set") && klass->tparam_count == 1) {
                Type* applied = calloc(1, sizeof(Type));
                applied->kind = TY_CLASS;
                applied->klass = klass;
                applied->targ_count = 1;
                applied->targs[0] = &ty_int;
                return applied;
            }
            anno = klass->type;
        } else {
            anno = find_type_alias(ident->str, ident->len);
            if (anno && token->kind == TK_SYMBOL && token->len == 1 && token->str[0] == '<') {
                error_at(token_start(ident), token_end(ident), "型の別名`%.*s`に型引数は付けられません", ident->len, ident->str);
            }
        }
    }
    if (!anno) {
        error_at(token_start(ident), token_end(ident), "型`%.*s`は定義されていません", ident->len, ident->str);
    }
    return anno;
}

// 型注釈などの通常の入口。先頭は要素位置ではない
Type* parse_type() {
    return parse_type_head(false);
}

// 関数の戻り値注釈の入口。先頭だけ戻り値位置として
// `void` を許す
Type* parse_return_type() {
    parsing_return_type = true;
    Type* t = parse_type_head(false);
    parsing_return_type = false;
    return t;
}
