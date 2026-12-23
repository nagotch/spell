#include "spell.h"

// ---- 生成アセンブリのテキスト短縮 ----
//
// 照合専用: spell の通常経路が使う後処理は src/asm_post.sp。
// 規則を変えるときは両方を直し、tests/asm_post.py で全バイト一致を確認する。
//
// peephole_asm の後段に繋ぐパス。生成テキストへの決定的な
// 書き換えで、アセンブラが受理する意味は変えない。
// カンマ直後の空白除去はバイト数だけの短縮（行数は
// 変わらない）ため外した。生成コード短縮の方針は行数基準。

// ラベル短縮: ファイル内で定義されているラベルを短い名前へ付け
// 替える。定義（行頭の `<名前>:` ）を集めて対応表を作り、参照は
// シンボル全体が一致するトークンだけを置換する（接頭辞の重なり
// では誤置換しない）。付け替え先の形:
//   - `.` で始まる名前（関数内の局所ラベル）→ `.L<番号>`。ドット
//     を保つのは、GAS / NASM ともドット付きを「直前の非局所ラベ
//     ルに属する局所ラベル」と解釈するためで、元が局所ラベルな
//     ら意味もそのまま保たれる
//   - それ以外 → `L<番号>`
// 付け替えないもの:
//   - `main`（入口）と、`.global` で宣言されている名前（外部との
//     インタフェースなので元の名前を保つ）
//   - `__rt_spell_` で始まる名前（実行時ヘルパ。生成物の観測点と
//     してテストや診断が名前で参照する）
//   - `spell_g_` で始まる名前（グローバル変数。ソースとの対応を
//     保つ。テストも名前で参照する）
// 定義されていない名前（malloc 等の extern）は定義集合に入らない
// ので自動的に対象外になる。生成する名前は、テキストに現れる名前
// （定義済みラベルと、参照だけが存在する extern 等の両方）の中に
// 同名があればその番号を飛ばして衝突を避ける。
//
// 置換はトークン単位で、`.quad <ラベル> + 16` のような式の中の
// 参照にも追随する。引用符の中は触らない（カンマ除去と同じ扱い）。

// 可変長バッファへの追加（ラベル短縮の出力組み立て用）
static void buf_append(char** buf, int* len, int* cap, const char* s, int n) {
    if (*len + n + 1 > *cap) {
        while (*len + n + 1 > *cap) {
            *cap *= 2;
        }
        *buf = realloc(*buf, *cap);
    }
    memcpy(*buf + *len, s, n);
    *len += n;
}

// GAS のシンボル文字（英字・数字・_ . $。先頭は数字不可）
static bool is_symbol_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
        || c == '_' || c == '.' || c == '$';
}

static bool is_symbol_char(char c) {
    return is_symbol_start(c) || (c >= '0' && c <= '9');
}

typedef struct {
    const char* name;  // src 内を指す
    int len;
    bool removable;   // 単独行の局所ラベル定義で、参照が未検出
    char newname[24];  // 付け替え先（付け替えないものは空）
} LabelDef;

static unsigned label_hash(const char* s, int len) {
    unsigned h = 5381;
    for (int i = 0; i < len; i++) {
        h = h * 33 + (unsigned char)s[i];
    }
    return h;
}

static LabelDef* find_label_def(LabelDef* defs, const int* htable, int hcap,
                                const char* name, int len) {
    unsigned h = label_hash(name, len) & (hcap - 1);
    while (htable[h]) {
        LabelDef* def = &defs[htable[h] - 1];
        if (def->len == len && !memcmp(def->name, name, len)) {
            return def;
        }
        h = (h + 1) & (hcap - 1);
    }
    return NULL;
}

char* asm_shorten_labels(char* src) {
    int n = (int)strlen(src);
    // 第1パス: `.global` の名前と、ラベル定義を集める
    LabelDef* defs = NULL;
    int ndefs = 0, defs_cap = 0;
    const char** globals = NULL;
    int nglobals = 0, globals_cap = 0;
    for (int i = 0; i < n;) {
        int eol = i;
        while (eol < n && src[eol] != '\n') {
            eol++;
        }
        int len = eol - i;
        const char* line = src + i;
        if (len > 8 && !memcmp(line, ".global ", 8)) {
            if (nglobals == globals_cap) {
                globals_cap = globals_cap ? globals_cap * 2 : 16;
                globals = realloc(globals, globals_cap * sizeof(char*));
            }
            globals[nglobals++] = line + 8;
            // 名前の長さは行末まで（`.global <名前>` の形しか出ない）
            i = eol + 1;
            continue;
        }
        if (len >= 2 && is_symbol_start(line[0])) {
            int j = 1;
            while (j < len && is_symbol_char(line[j])) {
                j++;
            }
            if (j < len && line[j] == ':' && (j + 1 == len || line[j + 1] == ' ')) {
                if (ndefs == defs_cap) {
                    defs_cap = defs_cap ? defs_cap * 2 : 256;
                    defs = realloc(defs, defs_cap * sizeof(LabelDef));
                }
                defs[ndefs].name = line;
                defs[ndefs].len = j;
                defs[ndefs].removable = j + 1 == len && line[0] == '.';
                defs[ndefs].newname[0] = '\0';
                ndefs++;
            }
        }
        i = eol + 1;
    }
    // `.global` の名前の長さ（上の収集では行頭ポインタだけ覚えた
    // ので、ここで名前部分の長さを求めておく）
    int* global_lens = malloc((nglobals ? nglobals : 1) * sizeof(int));
    for (int g = 0; g < nglobals; g++) {
        int l = 0;
        while (is_symbol_char(globals[g][l])) {
            l++;
        }
        global_lens[g] = l;
    }
    // 付け替え表（ハッシュ: 名前 → defs の添字 + 1、0 は無し。
    // 容量は定義数の4倍以上の2の冪にして、埋まり切らないように）
    int hcap = 1024;
    while (hcap < (ndefs + 1) * 4) {
        hcap *= 2;
    }
    int* htable = calloc(hcap, sizeof(int));
    for (int d = 0; d < ndefs; d++) {
        unsigned h = label_hash(defs[d].name, defs[d].len) & (hcap - 1);
        while (htable[h]) {
            h = (h + 1) & (hcap - 1);
        }
        htable[h] = d + 1;
    }
    // テキストに現れる全シンボルトークンの集合。付け替え候補が、
    // 定義されていない参照名（extern 等）と衝突してそちらを取り
    // 込んでしまう事故を防ぐため、候補の予約名として使う
    const char** used_names = NULL;
    int* used_lens = NULL;
    int nused = 0, used_cap = 0;
    {
        bool q = false;
        for (int i = 0; i < n;) {
            char c = src[i];
            if (c == '\n') {
                q = false;
                i++;
                continue;
            }
            if (q && c == '\\' && i + 1 < n) {
                i += 2;
                continue;
            }
            if (c == '"') {
                q = !q;
                i++;
                continue;
            }
            if (!q && is_symbol_start(c)) {
                int j = i + 1;
                while (j < n && is_symbol_char(src[j])) {
                    j++;
                }
                // アドレス式やデータ式も含む全シンボル参照と、
                // 同名の重複定義がある場合はラベルを残す。
                if (c == '.') {
                    LabelDef* def = find_label_def(defs, htable, hcap, src + i, j - i);
                    if (def && def->name != src + i) {
                        def->removable = false;
                    }
                }
                if (nused == used_cap) {
                    used_cap = used_cap ? used_cap * 2 : 1024;
                    used_names = realloc(used_names, used_cap * sizeof(char*));
                    used_lens = realloc(used_lens, used_cap * sizeof(int));
                }
                used_names[nused] = src + i;
                used_lens[nused] = j - i;
                nused++;
                i = j;
                continue;
            }
            i++;
        }
    }
    int ucap = 1024;
    while (ucap < (nused + 1) * 4) {
        ucap *= 2;
    }
    int* utable = calloc(ucap, sizeof(int));
    for (int t = 0; t < nused; t++) {
        unsigned h = label_hash(used_names[t], used_lens[t]) & (ucap - 1);
        bool dup = false;
        while (utable[h]) {
            if (used_lens[utable[h] - 1] == used_lens[t]
                    && !memcmp(used_names[utable[h] - 1], used_names[t], used_lens[t])) {
                dup = true;
                break;
            }
            h = (h + 1) & (ucap - 1);
        }
        if (!dup) {
            utable[h] = t + 1;
        }
    }
    // 番号の割り当て: main・.global 名・__rt_spell_・spell_g_ は
    // 付け替えない。候補の名前が定義済みラベルの中に既にあれば、
    // その番号は飛ばす
    int next_no = 1;
    for (int d = 0; d < ndefs; d++) {
        if (defs[d].len == 4 && !memcmp(defs[d].name, "main", 4)) {
            continue;
        }
        if ((defs[d].len >= 11 && !memcmp(defs[d].name, "__rt_spell_", 11))
                || (defs[d].len >= 8 && !memcmp(defs[d].name, "spell_g_", 8))) {
            continue;
        }
        bool excluded = false;
        for (int g = 0; g < nglobals && !excluded; g++) {
            excluded = global_lens[g] == defs[d].len
                && !memcmp(globals[g], defs[d].name, defs[d].len);
        }
        if (excluded) {
            continue;
        }
        // 同名の定義が既に付け替え済みなら、それに揃える（定義の
        // 重複は現行の出力でもアセンブルできないが、付け替えで
        // 定義と参照がずれる事故だけは避ける）
        {
            unsigned h = label_hash(defs[d].name, defs[d].len) & (hcap - 1);
            while (htable[h]) {
                LabelDef* o = &defs[htable[h] - 1];
                if (o->len == defs[d].len && !memcmp(o->name, defs[d].name, defs[d].len)) {
                    if (o != &defs[d] && o->newname[0]) {
                        memcpy(defs[d].newname, o->newname, strlen(o->newname) + 1);
                    }
                    break;
                }
                h = (h + 1) & (hcap - 1);
            }
            if (defs[d].newname[0]) {
                continue;
            }
        }
        for (;;) {
            char cand[24];
            // 局所ラベル（`.` 始まり）はドットを保って `.L<番号>`、
            // それ以外は `L<番号>` にする
            int clen = defs[d].name[0] == '.'
                ? snprintf(cand, sizeof(cand), ".L%d", next_no)
                : snprintf(cand, sizeof(cand), "L%d", next_no);
            unsigned h = label_hash(cand, clen) & (hcap - 1);
            bool clash = false;
            while (htable[h]) {
                LabelDef* o = &defs[htable[h] - 1];
                if (o->len == clen && !memcmp(o->name, cand, clen)) {
                    clash = true;
                    break;
                }
                h = (h + 1) & (hcap - 1);
            }
            if (!clash) {
                // 参照だけが存在する名前（extern 等）とも衝突
                // させない
                unsigned uh = label_hash(cand, clen) & (ucap - 1);
                while (utable[uh]) {
                    if (used_lens[utable[uh] - 1] == clen
                            && !memcmp(used_names[utable[uh] - 1], cand, clen)) {
                        clash = true;
                        break;
                    }
                    uh = (uh + 1) & (ucap - 1);
                }
            }
            if (!clash) {
                memcpy(defs[d].newname, cand, clen + 1);
                next_no++;
                break;
            }
            next_no++;
        }
    }
    // 第2パス: トークン単位で置換しながら出力する（出力が入力より
    // 長くなる場合に備えて可変長バッファで組み立てる）
    int ocap = n + 64;
    char* out = malloc(ocap);
    int o = 0;
    bool in_quote = false;
    for (int i = 0; i < n;) {
        char c = src[i];
        if (c == '\n') {
            in_quote = false;
            buf_append(&out, &o, &ocap, &c, 1);
            i++;
            continue;
        }
        if (in_quote && c == '\\' && i + 1 < n) {
            buf_append(&out, &o, &ocap, src + i, 2);
            i += 2;
            continue;
        }
        if (c == '"') {
            in_quote = !in_quote;
            buf_append(&out, &o, &ocap, &c, 1);
            i++;
            continue;
        }
        if (!in_quote && c >= '0' && c <= '9') {
            // 数値リテラル（10進・0x形）は丸ごと写す。`0x1F` の
            // `x1F` 部分をシンボルとして誤って付け替えないため
            int j = i + 1;
            while (j < n && is_symbol_char(src[j])) {
                j++;
            }
            buf_append(&out, &o, &ocap, src + i, j - i);
            i = j;
            continue;
        }
        if (!in_quote && is_symbol_start(c)) {
            int j = i + 1;
            while (j < n && is_symbol_char(src[j])) {
                j++;
            }
            int tlen = j - i;
            LabelDef* def = find_label_def(defs, htable, hcap, src + i, tlen);
            if (def && def->removable && def->name == src + i && def->newname[0] == '.') {
                // 短縮名が .L<数字> になる定義を落とし、残る番号を保つ。
                i = j + 1;  // コロン
                if (i < n) {
                    i++;    // 改行
                }
                continue;
            }
            if (def && def->newname[0]) {
                buf_append(&out, &o, &ocap, def->newname, (int)strlen(def->newname));
            } else {
                buf_append(&out, &o, &ocap, src + i, tlen);
            }
            i = j;
            continue;
        }
        buf_append(&out, &o, &ocap, &c, 1);
        i++;
    }
    out[o] = '\0';
    free(defs);
    free(globals);
    free(global_lens);
    free(htable);
    free(used_names);
    free(used_lens);
    free(utable);
    return out;
}

// インデント復活: 命令行とデータ定義（.zero / .byte /
// .quad）の行頭に2スペースを付ける。ラベル定義（空白を含まず
// `:` で終わる行）とセクション系ディレクティブ（.text / .data /
// .bss / .global / .balign / .intel_syntax / .section 等、上記
// データ定義以外のドット始まり行）は行頭のまま。空行と、既に
// 字下げされている行（min/max の cmov が該当）もそのまま。
// 生成コードの
// 短縮で減らしたいのはバイト数ではなく行数という先輩の方針に
// よる。行数は変わらない。ラベル短縮の後段に置くことで、前段
// パスの行頭前提（ラベル定義・.text 等の検出）を壊さない
char* asm_add_indent(char* src) {
    int n = (int)strlen(src);
    // 全行が字下げ対象でも増分は行数×2以下。行数は改行数+1以下
    int lines = 1;
    for (int i = 0; i < n; i++) {
        if (src[i] == '\n') {
            lines++;
        }
    }
    char* out = malloc(n + 2 * lines + 1);
    int o = 0;
    const char* p = src;
    while (*p) {
        const char* nl = strchr(p, '\n');
        int len = nl ? (int)(nl - p) : (int)strlen(p);
        bool indent = len > 0 && p[0] != ' ' && p[0] != '\t';
        if (indent && p[len - 1] == ':'
                && !memchr(p, ' ', len) && !memchr(p, '\t', len)) {
            indent = false;  // ラベル定義
        }
        if (indent && p[0] == '.') {
            // データ定義だけ字下げし、それ以外のドット始まり
            // （セクション系ディレクティブ）は行頭に置く
            bool data = (len > 5 && !memcmp(p, ".zero", 5) && p[5] == ' ')
                || (len > 5 && !memcmp(p, ".byte", 5) && p[5] == ' ')
                || (len > 5 && !memcmp(p, ".quad", 5) && p[5] == ' ');
            indent = data;
        }
        if (indent) {
            out[o++] = ' ';
            out[o++] = ' ';
        }
        memcpy(out + o, p, len);
        o += len;
        if (nl) {
            out[o++] = '\n';
            p = nl + 1;
        } else {
            p += len;
        }
    }
    out[o] = '\0';
    return out;
}
