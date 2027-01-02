// 補完とシグネチャヘルプ。
//
// カーソル位置の書きかけは構文として壊れていることが多いので、書きかけの語を
// 仮の識別子に置き換え、開いたままの括弧を閉じた本文を作ってから型検査する。
// 受け手の型は、仮の識別子をメンバに持つノードの左側の型から分かる。
// カーソル位置に依存するので版ごとのキャッシュは使わず、要求ごとに子を起こす。
#define _POSIX_C_SOURCE 200809L
#include "lsp_internal.h"
#include "lsp_builtins.h"
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>

#define PROBE "__lsp_cursor__"
#define PROBE_LEN (sizeof(PROBE) - 1)

static bool ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static bool word_is(const char* s, long len, const char* word) {
    return (long)strlen(word) == len && !memcmp(s, word, (size_t)len);
}

static long line_start_of(const char* text, long off) {
    while (off > 0 && text[off - 1] != '\n') off--;
    return off;
}

static long line_end_of(const char* text, long off) {
    while (text[off] && text[off] != '\n') off++;
    return off;
}

// 行の字下げの幅。空行やコメントだけの行は -1（属性 `#[...]` の行は数える）
static long indent_of(const char* text, long line_start) {
    long i = line_start;
    while (text[i] == ' ' || text[i] == '\t' || text[i] == '\r') i++;
    return !text[i] || text[i] == '\n' || (text[i] == '#' && text[i + 1] != '[') ? -1 : i - line_start;
}

// ===== 仮の本文を作る（親プロセス側） =====

// '{' の後ろに何も無ければ、ブロックの開き括弧とみなす
static bool opens_block(const char* text, long brace) {
    long i = brace + 1;
    while (text[i] == ' ' || text[i] == '\t' || text[i] == '\r') i++;
    return !text[i] || text[i] == '\n' || text[i] == '#';
}

// 位置 pos を含む文の先頭（開いた括弧があれば、その最も外側の行の先頭）
static long statement_start(const char* text, long pos, const LspLexState* st) {
    for (int i = 0; i < st->depth; i++) {
        if (st->kind[i] == '(' || st->kind[i] == '[') {
            return line_start_of(text, st->open[i]);
        }
    }
    return line_start_of(text, pos);
}

// 文がブロックの頭（`if` など）で `:` がまだ無ければ、足す文字列を返す
static const char* header_suffix(const char* text, long stmt, long pos) {
    long i = stmt;
    while (text[i] == ' ' || text[i] == '\t') i++;
    long w = i;
    while (ident_char(text[w])) w++;
    static const char* heads[] = {"if", "elif", "while", "for", "def", "class", "else", "match", "case"};
    bool head = false;
    for (size_t k = 0; k < sizeof(heads) / sizeof(*heads); k++) {
        head |= word_is(text + i, w - i, heads[k]);
    }
    if (!head) return "";
    char* code = calloc((size_t)pos + 1, 1);
    LspLexState st;
    lsp_lex(text, pos, code, &st);
    int depth = 0;
    bool closed = false;
    for (long k = stmt; k < pos; k++) {
        if (!code[k]) continue;
        char c = text[k];
        if (c == '(' || c == '[') depth++;
        else if (c == ')' || c == ']') depth--;
        else if (c == '{' && opens_block(text, k)) closed = true;
        else if (c == ':' && depth == 0 && text[k + 1] != '=') closed = true;
    }
    free(code);
    if (closed) return "";
    // 本体がもう書かれていれば `:` だけ、無ければ空の本体も足す
    long indent = indent_of(text, line_start_of(text, stmt));
    long next = line_end_of(text, pos);
    while (text[next]) {
        next++;
        long n = indent_of(text, next);
        if (n >= 0) return n > indent ? ":" : ": pass";
        next = line_end_of(text, next);
    }
    return ": pass";
}

// [cut_start, cut_end) を仮の識別子に置き換えた本文を作る。
// keep_line が false なら、同じ行の残りを捨てて、開いた括弧を閉じる
static char* build_probe(const char* text, long cut_start, long cut_end, bool keep_line) {
    Buf b = {0};
    buf_addn(&b, text, cut_start);
    buf_adds(&b, PROBE);
    if (keep_line) {
        buf_adds(&b, text + cut_end);
        return b.data;
    }
    LspLexState st;
    lsp_lex(text, cut_start, NULL, &st);
    long stmt = statement_start(text, cut_start, &st);
    for (int i = st.depth - 1; i >= 0 && st.open[i] >= stmt; i--) {
        char k = st.kind[i];
        if (k == '{' && opens_block(text, st.open[i])) break;
        const char* close = k == '(' ? ")" : k == '[' ? "]" : k == '{' || k == '$' ? "}"
                            : k == '"' ? "\"" : "'";
        buf_adds(&b, close);
    }
    buf_adds(&b, header_suffix(text, stmt, cut_start));
    buf_adds(&b, text + line_end_of(text, cut_end));
    return b.data;
}

// ===== 解析（子プロセス側） =====

typedef struct {
    Node* node; // 仮の識別子をメンバに持つノード
    Node* left; // その受け手（型検査で書き換わる前に控える）
    Function* func;
} ProbeHit;

typedef struct {
    const char* name;
    int len;
    long offset;   // 最初の束縛の位置
    Type* type;
    bool global;
    bool header;   // for / def の行で束縛され、本体で見える
    bool comprehension;
    const Function* lambda_scope; // ラムダの引数なら、その定義
    const Node* lambda; // 束縛している関数値の定義（ローカル関数・ラムダ）
} VarInfo;

typedef struct {
    const char* text; // 仮の本文
    long len;
    long cursor;      // 仮の識別子の位置
    Function* whole;
    Function* user;
    ProbeHit hits[16];
    int nhits;
    Function* cursor_func; // カーソルを含む関数
    const Function* cursor_parents[200];
    int nparents;
    VarInfo* vars;
    long nvars;
    long vars_cap;
    unsigned budget;
} Probe;

static bool in_probe(const Probe* p, const char* s) {
    uintptr_t base = (uintptr_t)p->text, pos = (uintptr_t)s;
    return pos >= base && pos < base + (uintptr_t)p->len;
}

static bool is_probe_name(const Probe* p, const Node* n) {
    return n->name == p->text + p->cursor && n->len == PROBE_LEN;
}

static void add_var(Probe* p, const Token* tok, Type* type, bool global, bool header,
                    bool comprehension, const Node* lambda) {
    if (!tok || tok->kind != TK_IDENT || !in_probe(p, tok->str)) return;
    if (tok->str == p->text + p->cursor) return;
    long offset = (long)((uintptr_t)tok->str - (uintptr_t)p->text);
    for (long i = 0; i < p->nvars; i++) {
        VarInfo* v = &p->vars[i];
        if (v->offset != offset) continue;
        if (!lsp_type_name(v->type)) v->type = type;
        if (lambda) v->lambda = lambda;
        v->header |= header;
        return;
    }
    if (p->nvars == p->vars_cap) {
        p->vars_cap = p->vars_cap ? p->vars_cap * 2 : 128;
        p->vars = realloc(p->vars, (size_t)p->vars_cap * sizeof(VarInfo));
    }
    VarInfo v = { tok->str, tok->len, offset, type, global, header, comprehension, NULL, lambda };
    p->vars[p->nvars++] = v;
}

static void add_lambda_param(Probe* p, const Function* fn, const Token* tok, Type* type) {
    long before = p->nvars;
    add_var(p, tok, type, false, false, false, NULL);
    if (p->nvars > before) p->vars[before].lambda_scope = fn;
}

static void add_params(Probe* p, Function* fn) {
    for (int i = 0; i < fn->nparams && i < MAX_PARAMS; i++) {
        add_var(p, fn->param_tokens[i], fn->param_types[i], false, true, false, NULL);
    }
}

static void add_binding(Probe* p, const Node* target, bool header, bool comprehension,
                        const Node* lambda, unsigned depth) {
    if (!target || depth >= 200) return;
    if (target->kind == ND_TGROUP) {
        for (const Node* t = target->body; t; t = t->next) {
            add_binding(p, t, header, comprehension, NULL, depth + 1);
        }
    } else if ((target->kind == ND_LVAR || target->kind == ND_GVAR) && target->tok
            && target->name == target->tok->str && target->len == target->tok->len
            && !word_is(target->name, target->len, "_")) {
        add_var(p, target->tok, target->type, target->kind == ND_GVAR, header, comprehension, lambda);
    }
}

typedef struct ProbeScope ProbeScope;
struct ProbeScope {
    Function* fn;
    const ProbeScope* outer;
};

static void visit(Probe* p, Node* list, const ProbeScope* scope, unsigned depth) {
    if (depth >= 200) return;
    for (Node* n = list; n && p->budget; n = n->next) {
        p->budget--;
        if ((n->kind == ND_MEMBER || n->kind == ND_MCALL) && is_probe_name(p, n) && n->left_child) {
            bool seen = false;
            for (int i = 0; i < p->nhits; i++) seen |= p->hits[i].node == n;
            if (!seen && p->nhits < 16) {
                ProbeHit hit = { n, n->left_child, scope->fn };
                p->hits[p->nhits++] = hit;
            }
        }
        if (n->tok && in_probe(p, n->tok->str) && n->tok->str == p->text + p->cursor) {
            p->cursor_func = scope->fn;
            p->nparents = 0;
            for (const ProbeScope* s = scope; s; s = s->outer) p->cursor_parents[p->nparents++] = s->fn;
        }
        if (n->kind == ND_FOR || n->kind == ND_COMPREHENSION) {
            bool comp = n->kind == ND_COMPREHENSION;
            add_binding(p, n->left_child, !comp, comp, NULL, depth);
            for (const Node* t = n->unpack_stmt ? n->unpack_stmt->body : NULL; t; t = t->next) {
                add_binding(p, t, !comp, comp, NULL, depth);
            }
        } else if (n->kind == ND_ASSIGN && !n->from_opassign) {
            const Node* value = n->right_child;
            const Node* lambda = value && value->kind == ND_LAMBDA && value->func ? value : NULL;
            add_binding(p, n->left_child, false, false, lambda, depth);
        } else if (n->kind == ND_MULTIASSIGN) {
            for (const Node* t = n->body; t; t = t->next) add_binding(p, t, false, false, NULL, depth);
        } else if (n->kind == ND_ARROW_L || n->kind == ND_ARROW_R) {
            add_binding(p, n->kind == ND_ARROW_L ? n->left_child : n->right_child, false, false, NULL, depth);
        } else if (n->kind == ND_LAMBDA && n->func) {
            // ローカル def の引数は本体で見える。ラムダの引数は式の中だけ
            bool local_def = n->tok && n->tok->kind == TK_KEYWORD && n->tok->keyword == KW_DEF;
            if (local_def) {
                add_params(p, n->func);
            } else {
                for (int i = 0; i < n->func->nparams && i < MAX_PARAMS; i++) {
                    add_lambda_param(p, n->func, n->func->param_tokens[i], n->func->param_types[i]);
                }
                if (n->func->nparams == 1 && !n->func->is_placeholder) {
                    add_lambda_param(p, n->func, n->tok, n->func->param_types[0]);
                }
            }
            ProbeScope inner = {n->func, scope};
            visit(p, n->func->body, &inner, depth + 1);
        }
        Node* children[] = {n->left_child, n->right_child, n->cond, n->then,
            n->els, n->init, n->inc, n->body,
            n->args == n->right_child ? NULL : n->args, n->named_args};
        for (size_t i = 0; i < sizeof(children) / sizeof(*children); i++) {
            visit(p, children[i], scope, depth + 1);
        }
    }
}

static void visit_all(Probe* p) {
    p->budget = 2000000;
    for (Function* f = p->user; f; f = f->next) {
        if (f->is_lambda) continue;
        if (f->name_tok && in_probe(p, f->name_tok->str)) add_params(p, f);
        ProbeScope scope = {f, NULL};
        visit(p, f->body, &scope, 0);
    }
}

typedef struct {
    const char* text; // 仮の本文
    const LspDocInfo* info;
    long cursor;
    // 補完
    bool member;
    const char* range_json; // 置き換える範囲
    bool paren_follows;     // 書きかけの語の直後が `(`
    bool require_cursor;   // 行を残した試行では、仮の識別子を読めたときだけ採用する
    const char* receiver;   // `.` の左の語（enum の名前を引く）
    int receiver_len;
    // シグネチャヘルプ
    const char* callee;
    int callee_len;
    int active;             // 何番目の引数か
    const char* named;      // `name=` 形なら name
    int named_len;
    int lambda_params;      // 引数が `(a, b) =>` で始まれば仮引数の個数
    bool parameter_offsets;
} ProbeArg;

// 仮の本文を型検査して p を埋める
static void analyze_probe(const ProbeArg* a, Probe* p) {
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        close(devnull);
    }
    char* copy = strdup(a->text);
    memset(p, 0, sizeof(*p));
    p->text = copy;
    p->len = (long)strlen(copy);
    p->cursor = a->cursor;
    Function* volatile user = NULL;
    Function* volatile whole = NULL;
    if (setjmp(*error_capture_begin()) == 0) {
        Function* loaded = NULL;
        Function* prog = lsp_load_document(copy, a->info, &loaded);
        user = loaded;
        whole = prog;
        desugar(prog);
        // 型検査で消える束縛とノードを先に控える
        p->user = loaded;
        visit_all(p);
        error_capture_set_continue(true);
        typecheck(prog);
        error_capture_set_continue(false);
    }
    error_capture_end();
    p->user = user;
    p->whole = whole;
    if (user) visit_all(p);
}

// ===== JSON の組み立て =====

typedef struct {
    Buf out;
    long count;
    const ProbeArg* arg;
    char** names; // 追加済みの名前
    long nnames;
    long names_cap;
} Items;

enum { KIND_METHOD = 2, KIND_FUNCTION = 3, KIND_FIELD = 5, KIND_VARIABLE = 6, KIND_CLASS = 7,
       KIND_PROPERTY = 10, KIND_KEYWORD = 14, KIND_ENUM_MEMBER = 20, KIND_CONSTANT = 21 };

static bool items_has(const Items* it, const char* name, int len) {
    for (long i = 0; i < it->nnames; i++) {
        if (word_is(name, len, it->names[i])) return true;
    }
    return false;
}

// 説明の 1 行目（組み込みの長い説明は最初の 1 文）
static char* first_line(const char* doc) {
    if (!doc) return NULL;
    while (*doc == '\n' || *doc == ' ') doc++;
    const char* end = strchr(doc, '\n');
    const char* period = strstr(doc, "。");
    if (period && (!end || period < end)) end = period + strlen("。");
    return end ? strndup(doc, (size_t)(end - doc)) : strdup(doc);
}

// 名前の重複は先に足したものを残す。suffix は挿入する語の後ろに付ける
static void add_item(Items* it, const char* name, int len, int kind, const char* suffix,
                     const char* detail, const char* doc, char rank) {
    if (len <= 0 || items_has(it, name, len)) return;
    if (it->nnames == it->names_cap) {
        it->names_cap = it->names_cap ? it->names_cap * 2 : 128;
        it->names = realloc(it->names, (size_t)it->names_cap * sizeof(char*));
    }
    char* label = strndup(name, (size_t)len);
    it->names[it->nnames++] = label;
    Buf* b = &it->out;
    buf_adds(b, it->count++ ? ",{\"label\":" : "{\"label\":");
    lsp_add_json_string(b, label);
    buf_addf(b, ",\"kind\":%d,\"sortText\":", kind);
    Buf sort = {0};
    buf_addf(&sort, "%c", rank);
    buf_adds(&sort, label);
    lsp_add_json_string(b, sort.data);
    buf_adds(b, ",\"filterText\":");
    lsp_add_json_string(b, label);
    if (detail) {
        buf_adds(b, ",\"detail\":");
        lsp_add_json_string(b, detail);
    }
    char* line = first_line(doc);
    if (line && *line) {
        buf_adds(b, ",\"documentation\":{\"kind\":\"markdown\",\"value\":");
        lsp_add_json_string(b, line);
        buf_adds(b, "}");
    }
    Buf insert = {0};
    buf_adds(&insert, label);
    buf_adds(&insert, suffix);
    buf_adds(b, ",\"textEdit\":{\"range\":");
    buf_adds(b, it->arg->range_json);
    buf_adds(b, ",\"newText\":");
    lsp_add_json_string(b, insert.data);
    buf_adds(b, "}}");
    free(sort.data);
    free(insert.data);
    free(line);
}

static const Class* origin_class(const Class* k) {
    return k && k->origin ? k->origin : k;
}

static char* signature_string(const Function* fn, int flags, const char* name, int name_len) {
    char* data = NULL;
    size_t size = 0;
    FILE* out = open_memstream(&data, &size);
    lsp_print_signature(out, fn, flags, name, name_len);
    fclose(out);
    return data;
}

// 組み込みの説明表から、(owner, name) の最初の行を引く
static const LspBuiltin* builtin_entry(const char* owner, const char* name, int len) {
    for (long i = 0; i < LSP_BUILTIN_COUNT; i++) {
        const LspBuiltin* b = &lsp_builtins[i];
        if (!strcmp(b->owner, owner) && word_is(name, len, b->name)) return b;
    }
    return NULL;
}

static void class_name(const Class* k, char* buf, size_t size) {
    k = origin_class(k);
    snprintf(buf, size, "%.*s", k->len, k->name);
}

static const char* method_doc(const Function* fn) {
    if (fn->attr_doc && *fn->attr_doc) return fn->attr_doc;
    if (!fn->from_prelude || !fn->klass) return NULL;
    char owner[128];
    class_name(fn->klass, owner, sizeof(owner));
    if (!strcmp(owner, "__array_ext")) strcpy(owner, "array");
    const LspBuiltin* b = builtin_entry(owner, fn->name, fn->len);
    return b ? b->doc : NULL;
}

// ===== ドット後の補完 =====

// 括弧の中に self 以外の引数があるか（多重定義のどれかが取れば true）
static bool takes_arguments(const Probe* p, const Function* method) {
    for (const Function* f = p->whole; f; f = f->next) {
        if (f->klass == method->klass && f->len == method->len
                && !memcmp(f->name, method->name, (size_t)f->len) && f->nparams > 1) return true;
    }
    return false;
}

static void add_method(Items* it, const Probe* p, const Function* fn, bool private_ok) {
    if (fn->is_lambda || fn->is_auto_method || fn->instance_of || fn->len <= 0) return;
    if (fn->len >= 2 && !memcmp(fn->name, "__", 2)) return;
    if (fn->name[0] == '_' && (fn->from_prelude || !private_ok)) return;
    const char* suffix = "";
    if (!fn->attr_property && !it->arg->paren_follows) suffix = takes_arguments(p, fn) ? "(" : "()";
    char* detail = signature_string(fn, LSP_SIG_SELF_SHORT, NULL, 0);
    add_item(it, fn->name, fn->len, fn->attr_property ? KIND_PROPERTY : KIND_METHOD, suffix,
             detail, method_doc(fn), '1');
    free(detail);
}

static void add_methods_of(Items* it, const Probe* p, const Class* klass, bool private_ok) {
    bool any = false;
    for (const Function* f = p->whole; f; f = f->next) {
        if (f->klass == klass) {
            add_method(it, p, f, private_ok);
            any = true;
        }
    }
    // 型引数を持つクラスの実体にメソッドがまだ無ければ、元の定義を使う
    if (!any && klass->origin) {
        for (const Function* f = p->whole; f; f = f->next) {
            if (f->klass == klass->origin) add_method(it, p, f, private_ok);
        }
    }
}

// コンパイラが直接処理するメソッド（len や append）は、説明の表から足す
static void add_builtin_methods(Items* it, const char* owner) {
    for (long i = 0; i < LSP_BUILTIN_COUNT; i++) {
        const LspBuiltin* b = &lsp_builtins[i];
        if (strcmp(b->owner, owner) || b->name[0] == '_') continue;
        bool call = strchr(b->signature, '(') != NULL;
        bool no_args = strstr(b->signature, "()") != NULL;
        // 引数が無く戻り値を持つ組み込みは、括弧なしで書ける
        bool property = !call || (no_args && strstr(b->signature, "->"));
        const char* suffix = property || it->arg->paren_follows ? "" : no_args ? "()" : "(";
        Buf detail = {0};
        buf_addf(&detail, "%s%s", call ? "def " : "", b->signature);
        add_item(it, b->name, (int)strlen(b->name), property ? KIND_PROPERTY : KIND_METHOD, suffix,
                 detail.data, b->doc, '1');
        free(detail.data);
    }
}

// 説明の表に行があるか、クラスの署名に書かれたフィールドか
static bool documented_field(const char* owner, const Field* f) {
    if (builtin_entry(owner, f->name, f->len)) return true;
    const LspBuiltin* klass = builtin_entry("", owner, (int)strlen(owner));
    const char* list = klass ? strchr(klass->signature, '{') : NULL;
    if (list) list++;
    for (const char* s = list; s && *s; s++) {
        if (!ident_char(s[-1]) && !strncmp(s, f->name, (size_t)f->len) && s[f->len] == ':') return true;
    }
    return false;
}

static void add_members(Items* it, const Probe* p, Type* type, const Function* context) {
    if (type->kind == TY_ARRAY) {
        const Class* array = find_class_by_lang("array");
        if (array) add_methods_of(it, p, array, false);
        const Class* ext = find_class("__array_ext", 11);
        if (ext) add_methods_of(it, p, ext, false);
        add_builtin_methods(it, "array");
        return;
    }
    const Class* klass = type->kind == TY_INT ? find_class_by_lang("int")
                         : type->kind == TY_CLASS ? type->klass : NULL;
    if (!klass) return;
    bool private_ok = context && context->klass && origin_class(context->klass) == origin_class(klass);
    char field_owner[128];
    class_name(klass, field_owner, sizeof(field_owner));
    bool library = builtin_entry("", field_owner, (int)strlen(field_owner)) != NULL;
    for (const Field* f = klass->fields; f; f = f->next) {
        if ((f->is_private || f->name[0] == '_') && !private_ok) continue;
        // 標準ライブラリのフィールドは、説明に載っている公開のものだけ
        if (library && !private_ok && !documented_field(field_owner, f)) continue;
        const char* type_name = lsp_type_name(f->type);
        Buf detail = {0};
        buf_addn(&detail, f->name, f->len);
        if (type_name) buf_addf(&detail, ": %s", type_name);
        add_item(it, f->name, f->len, KIND_FIELD, "", detail.data, NULL, '0');
        free(detail.data);
    }
    add_methods_of(it, p, klass, private_ok);
    char owner[128];
    class_name(klass, owner, sizeof(owner));
    add_builtin_methods(it, owner);
}

// 型検査されない本体（型引数を持つクラスのメソッドなど）の式の型を、
// 引数とフィールドの注釈から引く
static Type* declared_type(const Node* n, const Function* f) {
    if (n->type && n->type->kind != TY_UNKNOWN) return n->type;
    if (n->kind == ND_LVAR) {
        for (int k = 0; k < f->nparams && k < MAX_PARAMS; k++) {
            if (n->offset == layout_param_offset(k)) return f->param_types[k];
        }
    } else if (n->kind == ND_MEMBER && n->left_child && n->name) {
        Type* base = declared_type(n->left_child, f);
        const Class* k = base && base->kind == TY_CLASS ? base->klass : NULL;
        for (const Field* field = k ? k->fields : NULL; field; field = field->next) {
            if (field->len == n->len && !memcmp(field->name, n->name, (size_t)n->len)) return field->type;
        }
    }
    return NULL;
}

// 仮の識別子の受け手の型。分からなければ NULL
static Type* receiver_type(const Probe* p, const Function** context) {
    for (int i = 0; i < p->nhits; i++) {
        const ProbeHit* h = &p->hits[i];
        *context = h->func;
        if (h->left->type && h->left->type->kind != TY_UNKNOWN) return h->left->type;
    }
    for (int i = 0; i < p->nhits; i++) {
        const ProbeHit* h = &p->hits[i];
        Type* t = h->func ? declared_type(h->left, h->func) : NULL;
        if (t && t->kind != TY_UNKNOWN) {
            *context = h->func;
            return t;
        }
    }
    return NULL;
}

static void emit_items(int fd, Items* it) {
    lsp_write_section(fd, LSP_SEC_TEXT, it->out.data ? it->out.data : "", it->out.len);
}

static void member_child(const void* arg, int fd) {
    const ProbeArg* a = arg;
    Probe p;
    analyze_probe(a, &p);
    Items it = {0};
    it.arg = a;
    const Function* context = NULL;
    Type* type = receiver_type(&p, &context);
    if (type) {
        add_members(&it, &p, type, context);
    } else if (a->receiver_len > 0) {
        // `Color.` のような enum の名前の後ろはバリアント
        Class* k = find_class((char*)a->receiver, a->receiver_len);
        for (const EnumVariant* v = k && k->is_enum ? k->variants : NULL; v; v = v->next) {
            add_item(&it, v->name, v->len, KIND_ENUM_MEMBER, "", NULL, NULL, '0');
        }
    }
    if (type || it.count) emit_items(fd, &it);
}

// ===== 識別子の補完 =====

// バイト位置ごとの、開いている括弧の状態
typedef struct {
    long* opener; // その位置を囲む最も内側の `(` `[` の位置。無ければ -1
    long* brace;  // その位置を囲む最も内側の `{` の位置。無ければ -1
    long* statement; // 行頭、またはその行の最後の文区切り
} BlockMap;

static BlockMap block_map(const char* text, long len) {
    size_t count = (size_t)len + 1;
    BlockMap m = {calloc(count, sizeof(long)), calloc(count, sizeof(long)), calloc(count, sizeof(long))};
    char* code = calloc((size_t)len + 1, 1);
    LspLexState st;
    lsp_lex(text, len, code, &st);
    long opener = -1, brace = -1, statement = 0;
    for (long i = 0; i <= len; i++) {
        char c = i < len && code[i] ? text[i] : 0;
        if ((c == ')' || c == ']') && opener >= 0) opener = m.opener[opener];
        if (c == '}' && brace >= 0) brace = m.brace[brace];
        m.opener[i] = opener;
        m.brace[i] = brace;
        m.statement[i] = statement;
        if (c == '(' || c == '[') opener = i;
        if (c == '{') brace = i;
        if (c == '\n' || c == ';' || c == '{' || c == '}') statement = i + 1;
    }
    free(code);
    return m;
}

static bool enclosed_by(const long* openers, long pos, long open) {
    for (long o = openers[pos]; o >= 0; o = openers[o]) {
        if (o == open) return true;
    }
    return false;
}

// `(` が定義の引数の並びを開くか（`def 名前(` か、省略形の `:名前(`）。
// 定義の前には属性が並びうるので、行頭からではなく `(` から遡る
static bool opens_params(const char* text, long open) {
    long i = open;
    while (i > 0 && text[i - 1] == ' ') i--;
    if (i > 0 && text[i - 1] == '>') {
        while (i > 0 && text[i - 1] != '<' && text[i - 1] != '\n') i--;
        if (i > 0) i--;
    }
    long name_end = i;
    while (i > 0 && ident_char(text[i - 1])) i--;
    if (i == name_end) return false;
    while (i > 0 && (text[i - 1] == ' ' || text[i - 1] == '\t')) i--;
    if (i >= 3 && !memcmp(text + i - 3, "def", 3) && (i == 3 || !ident_char(text[i - 4]))) return true;
    // 省略形の `:` は行頭か属性の直後にある
    if (i == 0 || text[i - 1] != ':') return false;
    i--;
    while (i > 0 && (text[i - 1] == ' ' || text[i - 1] == '\t')) i--;
    return i == 0 || text[i - 1] == '\n' || text[i - 1] == ']';
}

// 束縛が cursor から見えるか。字下げ（波括弧の中では括弧の深さ）で
// ブロックを判定する
static bool visible_from(const Probe* p, const BlockMap* m, const VarInfo* v) {
    const char* text = p->text;
    long cursor = p->cursor;
    long off = v->offset;
    long line = line_start_of(text, off);
    long cursor_line = line_start_of(text, cursor);
    if (v->lambda_scope) {
        for (int i = 0; i < p->nparents; i++) {
            if (v->lambda_scope == p->cursor_parents[i]) return true;
        }
        return false;
    }
    // いま定義している最中の変数は出さない
    if (m->statement[off] == m->statement[cursor] && off < cursor && !v->header
            && !v->comprehension && m->opener[off] < 0) return false;
    // 内包表記やラムダの変数は、同じ括弧の中でだけ見える（def の引数は別）
    if (m->opener[off] >= 0 && !(v->header && opens_params(text, m->opener[off]))) {
        if (!enclosed_by(m->opener, cursor, m->opener[off])) return false;
        if (v->comprehension) return true;
    }
    long brace = m->brace[off];
    long level = indent_of(text, line);
    if (v->header) {
        // for / def の行の束縛は本体の中でだけ見える。同じ行の後ろは除く
        if (line == cursor_line) return off < cursor && m->statement[off] != m->statement[cursor];
        level++;
        long end = line_end_of(text, off);
        while (end > off && isspace((unsigned char)text[end - 1])) end--;
        if (text[end - 1] == '{') brace = end - 1;
    }
    if (brace >= 0) return off < cursor && enclosed_by(m->brace, cursor, brace);
    // 字下げも波括弧も無い束縛はトップレベル。後で定義されても関数の中から読める
    bool everywhere = p->cursor_func && !p->cursor_func->is_script && !v->header && level == 0;
    if (off > cursor) return everywhere;
    if (everywhere) return true;
    for (long pos = line_end_of(text, off); pos < cursor_line; pos = line_end_of(text, pos)) {
        pos++;
        long n = indent_of(text, pos);
        if (pos == cursor_line && n < 0) n = cursor - pos;
        // 括弧の中の継続行と空行は、ブロックを閉じない
        if (n >= 0 && n < level && m->opener[pos] < 0 && m->brace[pos] < 0) return false;
    }
    return true;
}

static void add_variables(Items* it, const Probe* p) {
    BlockMap map = block_map(p->text, p->len);
    // 新しい束縛を優先する（内側の同名の変数が先に並ぶように）
    for (long i = p->nvars - 1; i >= 0; i--) {
        const VarInfo* v = &p->vars[i];
        if (items_has(it, v->name, v->len) || !visible_from(p, &map, v)) continue;
        Buf detail = {0};
        if (v->lambda) {
            char* label = signature_string(v->lambda->func, 0, v->name, v->len);
            buf_adds(&detail, label);
            free(label);
        } else {
            const char* type = lsp_type_name(v->type);
            buf_addn(&detail, v->name, v->len);
            if (type) buf_addf(&detail, ": %s", type);
        }
        bool top = v->global || indent_of(p->text, line_start_of(p->text, v->offset)) == 0;
        add_item(it, v->name, v->len, KIND_VARIABLE, "", detail.data, NULL, top ? '1' : '0');
        free(detail.data);
    }
    free(map.opener);
    free(map.brace);
    free(map.statement);
}

static const char* const keywords[] = {
    "def", "class", "if", "elif", "else", "while", "for", "in", "break", "continue", "return",
    "and", "or", "not", "true", "false", "INF", "pass", "rw", "ro", "value", "enum", "match",
    "case", "type", "from", "import", "yn", "assert", "in_line", "in_str", "fn",
};

static void add_identifiers(Items* it, const Probe* p) {
    add_variables(it, p);
    for (const Function* f = p->user; f; f = f->next) {
        if (f->from_prelude || f->klass || f->is_lambda || f->instance_of || !f->name_tok
                || f->len <= 0 || (f->name[0] == '_' && !in_probe(p, f->name_tok->str))) continue;
        char* detail = signature_string(f, 0, NULL, 0);
        add_item(it, f->name, f->len, KIND_FUNCTION, "", detail, f->attr_doc, '2');
        free(detail);
    }
    for (const Class* k = spell_all_classes(); k; k = k->next) {
        if (!k->origin && k->decl_tok && in_probe(p, k->decl_tok->str)) {
            Buf detail = {0};
            buf_adds(&detail, "class ");
            buf_addn(&detail, k->name, k->len);
            add_item(it, k->name, k->len, KIND_CLASS, "", detail.data, NULL, '2');
            free(detail.data);
        }
        for (const EnumVariant* v = k->is_enum && !k->origin ? k->variants : NULL; v; v = v->next) {
            char owner[128];
            class_name(k, owner, sizeof(owner));
            add_item(it, v->name, v->len, KIND_ENUM_MEMBER, "", owner, NULL, '3');
        }
    }
    Token* alias;
    for (int i = 0; (alias = type_alias_name_at(i)); i++) {
        if (in_probe(p, alias->str)) add_item(it, alias->str, alias->len, KIND_CLASS, "", "type", NULL, '2');
    }
    // 標準ライブラリは、説明のある公開の関数だけを出す
    for (const Function* f = p->whole; f; f = f->next) {
        if (!f->from_prelude || f->klass || f->is_lambda || f->instance_of || f->len <= 0 || f->name[0] == '_') continue;
        const LspBuiltin* b = builtin_entry("", f->name, f->len);
        if (!b && !f->attr_doc) continue;
        char* detail = signature_string(f, 0, NULL, 0);
        add_item(it, f->name, f->len, KIND_FUNCTION, "", detail, f->attr_doc ? f->attr_doc : b->doc, '3');
        free(detail);
    }
    for (long i = 0; i < LSP_BUILTIN_COUNT; i++) {
        const LspBuiltin* b = &lsp_builtins[i];
        if (*b->owner) continue;
        int kind = strstr(b->signature, "class ") || !strncmp(b->signature, "enum ", 5) ? KIND_CLASS
                   : strchr(b->signature, '(') ? KIND_FUNCTION : KIND_CONSTANT;
        add_item(it, b->name, (int)strlen(b->name), kind, "", b->signature, b->doc, '3');
    }
    for (size_t i = 0; i < sizeof(keywords) / sizeof(*keywords); i++) {
        add_item(it, keywords[i], (int)strlen(keywords[i]), KIND_KEYWORD, "", NULL, NULL, '4');
    }
}

static void identifier_child(const void* arg, int fd) {
    const ProbeArg* a = arg;
    Probe p;
    analyze_probe(a, &p);
    if (a->require_cursor && !p.cursor_func) return;
    Items it = {0};
    it.arg = a;
    add_identifiers(&it, &p);
    emit_items(fd, &it);
}

// ===== シグネチャヘルプ =====

typedef struct {
    Buf out;
    int count;
    int active_signature;
    int active_parameter;
    int match;
    const ProbeArg* arg;
    char** labels;
    long nlabels;
} Signatures;

// label の引数リストを切り出して、JSON の署名を 1 つ足す
// `fn(int, T) -> U` のような関数型を含む仮引数の、関数が取る引数の個数
static int function_parameter_arity(const char* from, const char* end) {
    const char* fn = from;
    while (fn + 3 <= end && strncmp(fn, "fn(", 3)) fn++;
    if (fn + 3 > end) return 0;
    int depth = 0, commas = 0;
    const char* c = fn + 3;
    if (c < end && *c == ')') return 0;
    for (; c < end; c++) {
        if (*c == '(' || *c == '[' || *c == '<') depth++;
        else if (*c == ']' || (*c == '>' && c[-1] != '-') || (*c == ')' && depth > 0)) depth--;
        else if (*c == ')') break;
        else if (*c == ',' && depth == 0) commas++;
    }
    return commas + 1;
}

static void add_signature(Signatures* s, const char* label, const char* doc) {
    for (long i = 0; i < s->nlabels; i++) {
        if (!strcmp(s->labels[i], label)) return;
    }
    s->labels = realloc(s->labels, (size_t)(s->nlabels + 1) * sizeof(char*));
    s->labels[s->nlabels++] = strdup(label);
    Buf params = {0};
    int arity = 0; // いま入力している仮引数が取る関数の引数の個数
    int nparams = 0, rest = -1, named = -1;
    int depth = 0;
    const char* open = label;
    for (; *open; open++) {
        if (*open == '<') depth++;
        if (*open == '>' && depth > 0 && open[-1] != '-') depth--;
        if (*open == '(' && depth == 0) break;
    }
    if (*open) {
        long len = (long)strlen(label);
        char* code = calloc((size_t)len, 1);
        LspLexState st;
        lsp_lex(label, len, code, &st);
        const char* start = open + 1;
        for (const char* c = open + 1; *c; c++) {
            if (!code[c - label]) continue;
            if (*c == '(' || *c == '[' || *c == '<' || *c == '{') depth++;
            // `->` の `>` は型引数の閉じではない
            else if (*c == ']' || *c == '}' || (*c == '>' && c[-1] != '-') || (*c == ')' && depth > 0)) depth--;
            else if ((*c == ',' && depth <= 0) || (*c == ')' && depth <= 0)) {
                const char* from = start;
                while (from < c && *from == ' ') from++;
                if (from < c) {
                    if (nparams == s->arg->active) arity = function_parameter_arity(from, c);
                    buf_adds(&params, nparams ? ",{\"label\":" : "{\"label\":");
                    if (s->arg->parameter_offsets) {
                        long begin = lsp_col_units(label, 0, from - label, false);
                        long end = lsp_col_units(label, 0, c - label, false);
                        buf_addf(&params, "[%ld,%ld]", begin, end);
                    } else {
                        char* parameter = strndup(from, (size_t)(c - from));
                        lsp_add_json_string(&params, parameter);
                        free(parameter);
                    }
                    buf_adds(&params, "}");
                    if (!strncmp(from, "...", 3)) rest = nparams;
                    // `rw a: [int]` や `sep=s` の名前部分
                    const char* name = from;
                    if (!strncmp(name, "rw ", 3) || !strncmp(name, "ro ", 3)) name += 3;
                    int len = s->arg->named_len;
                    if (len > 0 && len <= c - name && !strncmp(name, s->arg->named, (size_t)len)
                            && (name + len == c || !ident_char(name[len]))) {
                        named = nparams;
                    }
                    nparams++;
                }
                start = c + 1;
                if (*c == ')') break;
            }
        }
        free(code);
    }
    int active = s->arg->active;
    if (named >= 0) active = named;
    else if (rest >= 0 && active > rest) active = rest;
    // 名前が一致する署名を優先し、次に引数の位置が収まる最初の署名を選ぶ。
    // ラムダを書いていれば、仮引数の個数が合う署名を先にする
    int match = named >= 0 ? 3 : active < nparams ? 1 : 0;
    if (match == 1 && s->arg->lambda_params && arity == s->arg->lambda_params) match = 2;
    if (match > s->match) {
        s->match = match;
        s->active_signature = s->count;
        s->active_parameter = active;
    }
    Buf* b = &s->out;
    buf_adds(b, s->count++ ? ",{\"label\":" : "{\"label\":");
    lsp_add_json_string(b, label);
    if (doc && *doc) {
        buf_adds(b, ",\"documentation\":{\"kind\":\"markdown\",\"value\":");
        lsp_add_json_string(b, doc);
        buf_adds(b, "}");
    }
    buf_adds(b, ",\"parameters\":[");
    buf_adds(b, params.data ? params.data : "");
    buf_adds(b, "]}");
    free(params.data);
}

static void add_function_signature(Signatures* s, const Function* fn) {
    char* label = signature_string(fn, LSP_SIG_OWNER, NULL, 0);
    const char* doc = method_doc(fn);
    if (!doc && fn->from_prelude && !fn->klass) {
        const LspBuiltin* b = builtin_entry("", fn->name, fn->len);
        if (b) doc = b->doc;
    }
    add_signature(s, label, doc);
    free(label);
}

static void add_builtin_signatures(Signatures* s, const char* owner, const char* name, int len) {
    for (long i = 0; i < LSP_BUILTIN_COUNT; i++) {
        const LspBuiltin* b = &lsp_builtins[i];
        if (strcmp(b->owner, owner) || !word_is(name, len, b->name)) continue;
        // クラス自体の行は署名ではない
        if (!strchr(b->signature, '(')) continue;
        Buf label = {0};
        if (*owner && strcmp(b->name, "__init__")) buf_addf(&label, "def %s.", owner);
        buf_adds(&label, b->signature);
        add_signature(s, label.data, b->doc);
        free(label.data);
    }
}

// 同じ名前を持つ、klass のメソッド（klass が NULL なら関数）をすべて足す
static void add_overloads(Signatures* s, const Probe* p, const Class* klass, const char* name, int len,
                          bool from_prelude) {
    for (const Function* f = p->whole; f; f = f->next) {
        if (f->klass != klass || f->is_lambda || f->instance_of || f->len != len
                || memcmp(f->name, name, (size_t)len)) continue;
        if (!klass && f->from_prelude != from_prelude) continue;
        add_function_signature(s, f);
    }
}

static void method_signatures(Signatures* s, const Probe* p, Type* type, const char* name, int len) {
    if (type->kind == TY_ARRAY) {
        const Class* array = find_class_by_lang("array");
        if (array) add_overloads(s, p, array, name, len, true);
        const Class* ext = find_class("__array_ext", 11);
        if (ext) add_overloads(s, p, ext, name, len, true);
        if (!s->count) add_builtin_signatures(s, "array", name, len);
        return;
    }
    const Class* klass = type->kind == TY_INT ? find_class_by_lang("int")
                         : type->kind == TY_CLASS ? type->klass : NULL;
    if (!klass) return;
    add_overloads(s, p, klass, name, len, false);
    if (!s->count && klass->origin) add_overloads(s, p, klass->origin, name, len, false);
    char owner[128];
    class_name(klass, owner, sizeof(owner));
    if (!s->count) add_builtin_signatures(s, owner, name, len);
}

static void constructor_signatures(Signatures* s, const Probe* p, const Class* klass) {
    char owner[128];
    class_name(klass, owner, sizeof(owner));
    bool user = klass->decl_tok && in_probe(p, klass->decl_tok->str);
    if (!user) {
        // 標準ライブラリの __init__ の実装は内部の引数を取ることがあるので、
        // 利用者が書く形（説明の表）を出す
        add_builtin_signatures(s, owner, "__init__", 8);
        const LspBuiltin* b = builtin_entry("", owner, (int)strlen(owner));
        const char* head = b ? strstr(b->signature, "class ") : NULL;
        if (!s->count && head) {
            const char* from = head + strlen("class ");
            Buf label = {0};
            buf_addn(&label, from, (long)strcspn(from, " \n{"));
            // `Dict<K, V>` は空白を含むので、`>` まで取り直す
            const char* gt = strchr(from, '>');
            if (strchr(label.data, '<') && gt) {
                label.len = 0;
                buf_addn(&label, from, gt + 1 - from);
            }
            buf_adds(&label, "()");
            add_signature(s, label.data, b->doc);
            free(label.data);
        }
        if (s->count) return;
    }
    add_overloads(s, p, klass, "__init__", 8, false);
    if (!s->count && user) {
        Buf label = {0};
        buf_addf(&label, "%s()", owner);
        add_signature(s, label.data, NULL);
        free(label.data);
    }
}

static void free_signatures(Signatures* s, const Probe* p) {
    const char* name = s->arg->callee;
    int len = s->arg->callee_len;
    // 利用者の定義は、同じ名前の組み込みより優先する
    add_overloads(s, p, NULL, name, len, false);
    if (s->count) return;
    // 関数値を持つ変数（ローカル関数・ラムダ）
    for (long i = p->nvars - 1; i >= 0; i--) {
        const VarInfo* v = &p->vars[i];
        if (v->len != len || memcmp(v->name, name, (size_t)len)) continue;
        BlockMap map = block_map(p->text, p->len);
        bool visible = visible_from(p, &map, v);
        free(map.opener);
        free(map.brace);
        free(map.statement);
        if (!visible) continue;
        Buf label = {0};
        if (v->lambda) {
            char* text = signature_string(v->lambda->func, 0, name, len);
            buf_adds(&label, text);
            free(text);
        } else if (v->type && v->type->kind == TY_FUNC) {
            buf_addn(&label, name, len);
            buf_adds(&label, ": ");
            buf_adds(&label, type_text(v->type));
        } else {
            continue;
        }
        // `name: fn(A, B) -> R` は最初の `(` の中が引数
        add_signature(s, label.data, NULL);
        free(label.data);
        return;
    }
    const Class* k = find_class((char*)name, len);
    Type* alias = find_type_alias((char*)name, len);
    if (!k && alias && alias->kind == TY_CLASS) k = alias->klass;
    if (k) {
        constructor_signatures(s, p, k);
        if (s->count) return;
    }
    add_overloads(s, p, NULL, name, len, true);
    // print や max のように、説明の表にしか署名が無い組み込み
    if (!s->count) add_builtin_signatures(s, "", name, len);
}

static void signature_child(const void* arg, int fd) {
    const ProbeArg* a = arg;
    Probe p;
    analyze_probe(a, &p);
    Signatures s = {0};
    s.arg = a;
    if (a->member) {
        const Function* context = NULL;
        Type* type = receiver_type(&p, &context);
        if (!type) return;
        method_signatures(&s, &p, type, a->callee, a->callee_len);
    } else {
        free_signatures(&s, &p);
    }
    if (!s.count) return;
    Buf b = {0};
    buf_adds(&b, "{\"signatures\":[");
    buf_adds(&b, s.out.data);
    buf_addf(&b, "],\"activeSignature\":%d,\"activeParameter\":%d}", s.active_signature, s.active_parameter);
    lsp_write_section(fd, LSP_SEC_TEXT, b.data, b.len);
}

// ===== 要求の処理（親プロセス側） =====

// 子を起こして、返ってきた区切り 1 つの中身を得る。無ければ NULL
static char* run_probe(LspChildFn fn, const ProbeArg* arg, bool* retry) {
    LspChildResult res = lsp_run_child(fn, arg);
    char* out = lsp_first_section(res.data, res.len, LSP_SEC_TEXT);
    if (retry) *retry = res.status == LSP_CHILD_OK || res.status == LSP_CHILD_CRASH;
    free(res.data);
    return out;
}

// `.` の左が数値リテラルなら、`.` は小数点
static bool number_before(const char* text, long dot) {
    long i = dot;
    while (i > 0 && ident_char(text[i - 1])) i--;
    return i < dot && isdigit((unsigned char)text[i]);
}

char* lsp_completion(const char* text, long off, const LspDocInfo* info, bool utf8) {
    const char* empty = "{\"isIncomplete\":false,\"items\":[]}";
    LspLexState st;
    lsp_lex(text, off, NULL, &st);
    long start = off, end = off;
    while (start > 0 && ident_char(text[start - 1])) start--;
    while (ident_char(text[end])) end++;
    if (st.in_literal || (start < end && isdigit((unsigned char)text[start]))) return strdup(empty);
    long prev = start;
    while (prev > 0 && (text[prev - 1] == ' ' || text[prev - 1] == '\t')) prev--;
    ProbeArg arg = {0};
    arg.info = info;
    arg.member = prev > 0 && text[prev - 1] == '.' && !(prev > 1 && text[prev - 2] == '.');
    if (arg.member && number_before(text, prev - 1)) return strdup(empty);
    // 名前を付ける位置では補完しない
    long word = prev;
    while (word > 0 && ident_char(text[word - 1])) word--;
    if (!arg.member && prev < start && (word_is(text + word, prev - word, "def")
            || word_is(text + word, prev - word, "class"))) return strdup(empty);
    if (arg.member) {
        long r = prev - 1;
        while (r > 0 && ident_char(text[r - 1])) r--;
        arg.receiver = text + r;
        arg.receiver_len = (int)(prev - 1 - r);
    }
    long start_line, start_char, end_line, end_char;
    lsp_offset_to_pos(text, start, utf8, &start_line, &start_char);
    lsp_offset_to_pos(text, end, utf8, &end_line, &end_char);
    char range[160];
    snprintf(range, sizeof(range), "{\"start\":{\"line\":%ld,\"character\":%ld},\"end\":{\"line\":%ld,\"character\":%ld}}",
             start_line, start_char, end_line, end_char);
    arg.range_json = range;
    long next = end;
    while (text[next] == ' ' || text[next] == '\t') next++;
    arg.paren_follows = text[next] == '(';
    arg.cursor = start;
    char* items = NULL;
    char* closed = build_probe(text, start, end, false);
    // 後ろの式や for 節を残して解析する。読めなければ行末までを閉じ直す
    char* kept = build_probe(text, start, end, true);
    LspChildFn child = arg.member ? member_child : identifier_child;
    bool retry = true;
    if (strcmp(kept, closed)) {
        arg.text = kept;
        arg.require_cursor = true;
        items = run_probe(child, &arg, &retry);
    }
    if (!items && retry) {
        arg.text = closed;
        arg.require_cursor = false;
        items = run_probe(child, &arg, NULL);
    }
    free(kept);
    free(closed);
    Buf b = {0};
    buf_adds(&b, "{\"isIncomplete\":false,\"items\":[");
    if (items) buf_adds(&b, items);
    buf_adds(&b, "]}");
    free(items);
    return b.data;
}

// `name<...>(` の型引数を後ろから読み飛ばし、`<` の位置を返す。違えば -1
static long skip_type_args_back(const char* text, long close) {
    int depth = 0;
    for (long i = close; i >= 0 && text[i] != '\n'; i--) {
        if (text[i] == '>' && !(i > 0 && text[i - 1] == '-')) depth++;
        else if (text[i] == '<' && --depth == 0) return i;
    }
    return -1;
}

// 大文字で始まる名前に `<` が続けば、型引数の開き
static bool type_name_before(const char* text, long at) {
    long i = at;
    while (i > 0 && ident_char(text[i - 1])) i--;
    return i < at && isupper((unsigned char)text[i]);
}

// open の括弧から off までの、同じ深さのカンマを数える
static int count_arguments(const char* text, const char* code, long open, long off, long* arg_start) {
    int depth = 0, angle = 0, commas = 0;
    *arg_start = open + 1;
    for (long i = open + 1; i < off; i++) {
        if (!code[i]) continue;
        char c = text[i];
        if (c == '(' || c == '[' || c == '{') depth++;
        else if (c == ')' || c == ']' || c == '}') depth--;
        else if (c == '<' && (angle > 0 || type_name_before(text, i))) angle++;
        else if (c == '>' && angle > 0 && text[i - 1] != '-') angle--;
        else if (c == ',' && depth == 0 && angle == 0) {
            commas++;
            *arg_start = i + 1;
        }
    }
    return commas;
}

// at から `(a, b) =>` の形のラムダが始まっていれば仮引数の個数、違えば 0
static int lambda_head_params(const char* text, const char* code, long at, long off) {
    if (at >= off || text[at] != '(') return 0;
    int depth = 0, commas = 0;
    for (long i = at + 1; i < off; i++) {
        if (!code[i]) continue;
        char c = text[i];
        if (c == '(' || c == '[' || c == '<') depth++;
        else if (c == ']' || (c == '>' && text[i - 1] != '-') || (c == ')' && depth > 0)) depth--;
        else if (c == ',' && depth == 0) commas++;
        else if (c == ')') {
            long next = i + 1;
            while (next < off && (text[next] == ' ' || text[next] == '\t')) next++;
            bool arrow = next + 1 < off && (text[next] == '=' || text[next] == '-') && text[next + 1] == '>';
            return arrow ? commas + 1 : 0;
        }
    }
    return 0;
}

char* lsp_signature_help(const char* text, long off, const LspDocInfo* info, bool parameter_offsets) {
    char* code = calloc((size_t)off + 1, 1);
    LspLexState st;
    lsp_lex(text, off, code, &st);
    char* result = NULL;
    for (int i = st.depth - 1; i >= 0; i--) {
        if (st.kind[i] == '{' && opens_block(text, st.open[i])) break;
        if (st.kind[i] != '(') continue;
        long open = st.open[i];
        long end = open;
        while (end > 0 && (text[end - 1] == ' ' || text[end - 1] == '\t')) end--;
        if (end > 0 && text[end - 1] == '>') {
            long lt = skip_type_args_back(text, end - 1);
            if (lt >= 0) end = lt;
        }
        long start = end;
        while (start > 0 && ident_char(text[start - 1])) start--;
        int len = (int)(end - start);
        static const char* not_calls[] = {"if", "elif", "while", "for", "in", "return", "and", "or", "not", "yn", "assert"};
        bool keyword = false;
        for (size_t k = 0; k < sizeof(not_calls) / sizeof(*not_calls); k++) {
            keyword |= word_is(text + start, len, not_calls[k]);
        }
        if (len == 0 || keyword || isdigit((unsigned char)text[start])) continue; // 式をまとめる括弧
        long prev = start;
        while (prev > 0 && (text[prev - 1] == ' ' || text[prev - 1] == '\t')) prev--;
        long word = prev;
        while (word > 0 && ident_char(text[word - 1])) word--;
        if (word_is(text + word, prev - word, "def")) break; // 定義の引数リスト
        ProbeArg arg = {0};
        arg.info = info;
        arg.parameter_offsets = parameter_offsets;
        arg.member = prev > 0 && text[prev - 1] == '.' && !(prev > 1 && text[prev - 2] == '.');
        arg.callee = text + start;
        arg.callee_len = len;
        long arg_start = 0;
        arg.active = count_arguments(text, code, open, off, &arg_start);
        while (arg_start < off && isspace((unsigned char)text[arg_start])) arg_start++;
        long n = arg_start;
        while (n < off && ident_char(text[n])) n++;
        long eq = n;
        while (eq < off && isspace((unsigned char)text[eq])) eq++;
        if (n > arg_start && eq < off && text[eq] == '=' && text[eq + 1] != '=' && text[eq + 1] != '>') {
            arg.named = text + arg_start;
            arg.named_len = (int)(n - arg_start);
        }
        arg.lambda_params = lambda_head_params(text, code, arg_start, off);
        // 呼び出し全体を仮の識別子に置き換える
        char* probe = build_probe(text, start, off, false);
        arg.text = probe;
        arg.cursor = start;
        result = run_probe(signature_child, &arg, NULL);
        free(probe);
        break;
    }
    free(code);
    return result ? result : strdup("null");
}
