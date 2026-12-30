#!/usr/bin/env python3
"""定義ジャンプ・ハイライト・参照・改名。

利用者の文書と標準ライブラリ・import したモジュールの定義へ飛べること、
改名した本文が同じ意味のまま解析できること、解析結果から答えることを
確かめる。
"""
import subprocess
import sys
import tempfile
from pathlib import Path
from urllib.parse import unquote

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient, apply_edits, col_units, position_offset

ROOT = Path(__file__).resolve().parents[2]
SPELL = ROOT / "src" / "spell"

LIBRARY = """\
class Box:
    v: int
    def __init__(self, v: int):
        self.v = v
    def grow(self):
        self.v += 1

def helper(x: int) -> int:
    return x + 1
"""

# ‹名前:番号› はその出現の印。同じ番号は同じ解決先を指す
MARKED = """\
from mylib import *

type ‹type:Grid› = [[int]]

class ‹c:Stack›<T>:
    ‹d:data›: [T]
    def __init__(‹s1:self›):
        ‹s1:self›.‹d:data› = []
    def ‹p:put›(‹s2:self›, ‹v:value›: T):
        ‹s2:self›.‹d:data›.append(‹v:value›)
    def ‹t:top›(‹s3:self›) -> T:
        return ‹s3:self›.‹d:data›[-1]

‹g:total› = 0
‹w:table› = [0] * 4

def ‹tick:tick›(‹step:step›: int):
    rw ‹g:total›, ‹w:table›
    ‹g:total› += ‹step:step›
    ‹w:table›[‹step:step›] = ‹g:total›

def ‹gen:twice›(‹ga:a›):
    return ‹ga:a› + ‹ga:a›

def ‹fact:fact›(‹n:n›: int) -> int:
    if ‹n:n› <= 1:
        return 1
    return ‹n:n› * ‹fact:fact›(‹n:n› - 1)

def never(‹q:q›):
    return ‹gen:twice›(‹q:q›)

def ‹walk:walk›(rw ‹gr:g›: ‹type:Grid›, ‹at:at›: int) -> int:
    if ‹at:at› >= ‹gr:g›.len:
        return 0
    ‹gr:g›[‹at:at›][0] = ‹at:at›
    return ‹gr:g›[‹at:at›][0] + ‹walk:walk›(‹gr:g›, ‹at:at› + 1)

def main():
    ‹st:s› = ‹c:Stack›<int>()
    ‹st:s›.‹p:put›(3)
    ‹ss:t›: ‹c:Stack›<str> = ‹c:Stack›<str>()
    ‹ss:t›.‹p:put›("z")
    print(‹st:s›.‹t:top›(), ‹ss:t›.‹t:top›(), ‹gen:twice›(1), ‹gen:twice›("a"))
    ‹tick:tick›(1)
    ‹grid:board› = [[0] * 2 for _ in 2]
    print(‹walk:walk›(‹grid:board›, 0), ‹fact:fact›(4), ‹g:total›, ‹w:table›)
    ‹key:key› = 2
    print([3, 1].sorted_by(‹lv:v› => ‹lv:v› - ‹key:key›).map(_ + ‹key:key›))
    print([3, 1].map(_ * 2).sum)
    ‹base:base› = 0
    def ‹rec:rec›(‹depth:d›: int):
        rw ‹base:base›
        if ‹depth:d› > 0:
            ‹base:base› += ‹depth:d›
            ‹rec:rec›(‹depth:d› - 1)
    ‹rec:rec›(3)
    ‹lo:lo›, ‹hi:hi› = 1, 2
    ‹lo:lo› <-> ‹hi:hi›
    print("😀 日本", f"{‹base:base›} {‹lo:lo›}", ‹hi:hi›)
    ‹box:box› = Box(helper(1))
    ‹box:box›.grow()
    print(‹box:box›.v)
    for ‹i:i›, ‹e:e› in [5, 6].enum:
        print(‹i:i› * ‹e:e›)
    match_me = Dot(2)
    match match_me:
        case Dot(‹m:mv›):
            print(‹m:mv›)

enum Shape:
    | Dot(int)
"""


def parse(marked):
    """印を外した本文と、(名前の開始位置, 終了位置, 番号) の一覧を返す。"""
    text, occurrences, i = "", [], 0
    while i < len(marked):
        if marked[i] == "‹":
            end = marked.index("›", i)
            key, name = marked[i + 1:end].split(":", 1)
            occurrences.append((len(text), len(text) + len(name), key))
            text += name
            i = end + 1
        else:
            text += marked[i]
            i += 1
    return text, occurrences


def position(text, offset, encoding):
    before = text[:offset]
    return {"line": before.count("\n"),
            "character": col_units(before[before.rfind("\n") + 1:], encoding)}


def span(text, range_, encoding):
    return (position_offset(text, range_["start"], encoding),
            position_offset(text, range_["end"], encoding))


def at(client, method, uri, text, offset, encoding, **extra):
    params = {"textDocument": {"uri": uri}, "position": position(text, offset, encoding)}
    params.update(extra)
    return client.request(method, params)


def output(directory, text):
    path = directory / "run.sp"
    path.write_text(text)
    result = subprocess.run([str(SPELL), str(path)], capture_output=True, text=True, timeout=120)
    assert result.returncode == 0, result.stderr
    return result.stdout


TEXT, OCCURRENCES = parse(MARKED)
GROUPS = {}
for start, end, key in OCCURRENCES:
    GROUPS.setdefault(key, []).append((start, end))

with tempfile.TemporaryDirectory(prefix="spell lsp 定義 ") as tmp:
    directory = Path(tmp).resolve()
    (directory / "mylib.sp").write_text(LIBRARY)
    main = directory / "main.sp"
    uri = main.as_uri()
    expected_output = output(directory, TEXT)

    for encoding in ("utf-8", "utf-16"):
        with LspClient([encoding], cwd="/") as client:
            capabilities = client.init["result"]["capabilities"]
            for name in ("definitionProvider", "documentHighlightProvider", "referencesProvider"):
                assert capabilities[name] is True, name
            assert capabilities["renameProvider"] == {"prepareProvider": True}
            assert client.open_and_check(uri, TEXT) == []
            faults = client.child_faults()

            for key, spans in GROUPS.items():
                definition = spans[0]
                for start, end in spans:
                    # ハイライトは同じ解決先の出現すべて
                    found = at(client, "textDocument/documentHighlight", uri, TEXT, start,
                               encoding)["result"]
                    assert [span(TEXT, h["range"], encoding) for h in found] == spans, \
                        (key, TEXT[start - 20:end + 5], found)
                    found = at(client, "textDocument/references", uri, TEXT, start, encoding,
                               context={"includeDeclaration": True})["result"]
                    assert [span(TEXT, r["range"], encoding) for r in found] == spans, (key, found)
                    target = at(client, "textDocument/definition", uri, TEXT, start,
                                encoding)["result"]
                    assert target["uri"] == uri
                    where = span(TEXT, target["range"], encoding)
                    # 汎用関数の呼び出し元より後に定義する名前もあるので、宣言を含むことを見る
                    assert where in spans, (key, where, spans)
                    # 識別子の直後でも同じ結果
                    assert at(client, "textDocument/definition", uri, TEXT, end,
                              encoding)["result"] == target

            # 定義は最初の束縛・宣言
            first = {key: spans[0] for key, spans in GROUPS.items()}
            for key, use in (("tick", -1), ("fact", -1), ("p", -1), ("t", -1), ("rec", -1),
                             ("g", -1), ("w", -1), ("base", -1), ("c", -1), ("type", -1)):
                target = at(client, "textDocument/definition", uri, TEXT, GROUPS[key][use][0],
                            encoding)["result"]
                assert span(TEXT, target["range"], encoding) == first[key], (key, target)
            # 宣言を含めない参照
            found = at(client, "textDocument/references", uri, TEXT, GROUPS["g"][1][0], encoding,
                       context={"includeDeclaration": False})["result"]
            assert len(found) == len(GROUPS["g"]) - 1
            # 書き込みと読み取り
            kinds = [h["kind"] for h in at(client, "textDocument/documentHighlight", uri, TEXT,
                                           GROUPS["base"][0][0], encoding)["result"]]
            assert kinds == [3, 2, 3, 2], kinds

            # 標準ライブラリと import したモジュールの定義へ飛ぶ
            def jump(fragment, name):
                start = TEXT.index(fragment) + fragment.index(name)
                target = at(client, "textDocument/definition", uri, TEXT, start, encoding)["result"]
                assert target, (fragment, name)
                assert target["uri"].startswith("file:///"), target
                path = Path(unquote(target["uri"][len("file://"):]))
                lines = path.read_text().split("\n")
                line = lines[target["range"]["start"]["line"]]
                piece = span(line, {"start": {"line": 0, "character": target["range"]["start"]["character"]},
                                    "end": {"line": 0, "character": target["range"]["end"]["character"]}},
                             encoding)
                assert line[piece[0]:piece[1]] == name, (fragment, line, target)
                return path

            assert jump(".sorted_by(", "sorted_by") == ROOT / "src" / "std" / "core.sp"
            assert jump(").map(", "map") == ROOT / "src" / "std" / "core.sp"
            # ループ融合で呼び出しが消えた `.sum` も配列のメソッドへ飛ぶ
            assert jump("2).sum", "sum") == ROOT / "src" / "std" / "core.sp"
            assert jump("= Box(helper(1))", "Box") == directory / "mylib.sp"
            assert jump("Box(helper(1))", "helper") == directory / "mylib.sp"
            assert jump(".grow()", "grow") == directory / "mylib.sp"
            assert jump(".v)", "v") == directory / "mylib.sp"
            # 定義の無い組み込みと、識別子でない位置は null
            for start in (TEXT.index("print("), TEXT.index("[5, 6].enum") + len("[5, 6].")):
                assert at(client, "textDocument/definition", uri, TEXT, start,
                          encoding)["result"] is None
            assert at(client, "textDocument/definition", uri, TEXT, TEXT.index("def main"),
                      encoding)["result"] is None
            assert client.child_faults() == faults, "キャッシュがあるのに fork しています"

            # 改名: 解決先の出現がすべて変わり、意味は変わらない
            for key, spans in GROUPS.items():
                if key.startswith("s") and key[1:].isdigit():
                    continue
                start = spans[-1][0]
                prepared = at(client, "textDocument/prepareRename", uri, TEXT, start,
                              encoding)["result"]
                assert span(TEXT, prepared["range"], encoding) == spans[-1], (key, prepared)
                assert prepared["placeholder"] == TEXT[spans[-1][0]:spans[-1][1]]
                new = "renamed_" + prepared["placeholder"]
                reply = at(client, "textDocument/rename", uri, TEXT, start, encoding, newName=new)
                assert "result" in reply, (key, reply)
                edits = reply["result"]["changes"][uri]
                assert [span(TEXT, e["range"], encoding) for e in edits] == spans, (key, edits)
                renamed = apply_edits(TEXT, edits, encoding)
                if encoding == "utf-8":
                    assert output(directory, renamed) == expected_output, key

            def refused(fragment, name, new="other", prepare=True):
                start = TEXT.index(fragment) + fragment.index(name)
                reply = at(client, "textDocument/rename", uri, TEXT, start, encoding, newName=new)
                assert "error" in reply, (fragment, reply)
                if prepare:
                    other = at(client, "textDocument/prepareRename", uri, TEXT, start, encoding)
                    assert other.get("error", other.get("result")) in (reply["error"], None), other
                return reply["error"]["message"]

            # std / prelude と、別のファイルの定義は改名しない
            assert "標準ライブラリ" in refused(".sorted_by(", "sorted_by")
            assert "別のファイル" in refused("Box(helper(1))", "helper")
            assert "別のファイル" in refused(".grow()", "grow")
            # 言語が名前で扱うもの
            assert "名前で扱う" in refused("def main", "main")
            assert "名前で扱う" in refused("(self, value", "self")
            assert "名前で扱う" in refused("__init__", "__init__")
            # 名前でない位置、使えない新しい名前
            assert refused("def main", "def")
            for bad in ("for", "1x", "a b", "_", "_1", "__x", "self", "main", ""):
                assert "名前に使えません" in refused("key = 2", "key", bad, prepare=False), bad
            # 改名先が別の定義と衝突すると意味が変わる
            assert "改名できません" in refused("key = 2", "key", "base", prepare=False)
            assert "改名できません" in refused("g[at][0] = at", "at", "g", prepare=False)
            assert "改名できません" in refused("total = 0", "total", "table", prepare=False)
            # 引数の違う同名関数（オーバーロード）になる改名は、意味が変わらないので通る
            start = TEXT.index("def fact") + 4
            reply = at(client, "textDocument/rename", uri, TEXT, start, encoding, newName="walk")
            overloaded = apply_edits(TEXT, reply["result"]["changes"][uri], encoding)
            if encoding == "utf-8":
                assert output(directory, overloaded) == expected_output
            assert "改名できません" in refused("key = 2", "key", "print", prepare=False)
            # 改名の検査で別の解析が走っても、元の文書の結果は変わらない
            assert at(client, "textDocument/documentHighlight", uri, TEXT, GROUPS["key"][0][0],
                      encoding)["result"]

            # 開いていない文書には null
            assert client.request("textDocument/definition", {
                "textDocument": {"uri": "file:///tmp/none.sp"},
                "position": {"line": 0, "character": 0}})["result"] is None

    # 型エラーが残っていても、解決できた名前は引ける。改名は診断の位置が保たれれば通る
    with LspClient(["utf-8"]) as client:
        source = "def f(a: int) -> int:\n    return a\nx: int = \"no\"\nprint(f(x))\n"
        assert client.open_and_check(uri, source)
        target = at(client, "textDocument/definition", uri, source, source.index("f(x)"), "utf-8")
        assert target["result"]["range"]["start"] == {"line": 0, "character": 4}
        reply = at(client, "textDocument/rename", uri, source, source.index("f(x)"), "utf-8",
                   newName="g")
        assert len(reply["result"]["changes"][uri]) == 2, reply

        # std の本文を開いたときは、std の関数は改名せず、ローカルは改名できる
        core = ROOT / "src" / "std" / "math.sp"
        body = core.read_text()
        assert client.open_and_check(core.as_uri(), body) == []
        start = body.index("def gcd(") + 4
        reply = at(client, "textDocument/prepareRename", core.as_uri(), body, start, "utf-8")
        assert "標準ライブラリ" in reply["error"]["message"], reply

print("lsp navigation: passed")
