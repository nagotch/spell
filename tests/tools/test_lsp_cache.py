#!/usr/bin/env python3
"""解析結果の版ごとのキャッシュ。

意味トークンとホバーは、編集の解析で作った結果から fork せずに答え、
編集すると新しい本文の結果に入れ替わる。
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient

URI = "file:///tmp/spell-lsp-cache.sp"
OTHER = "file:///tmp/spell-lsp-cache-other.sp"
FIRST = "def alpha(n: int) -> int:\n    return n\nprint(alpha(1))\n"
SECOND = "def beta(s: str) -> str:\n    return s\nx = 1\nprint(beta(\"a\"), x)\n"


def value(client, uri, line, character):
    result = client.hover(uri, line, character)
    return result and result["contents"]["value"]


with LspClient(["utf-8"]) as client:
    assert client.open_and_check(URI, FIRST) == []
    tokens_first = client.semantic_tokens(URI)
    assert tokens_first

    # 解析は編集のときの 1 回だけ。続く要求は fork しない
    faults = client.child_faults()
    assert faults > 0, "解析の子プロセスが回収されていません"
    for _ in range(10):
        assert client.semantic_tokens(URI) == tokens_first
        assert "alpha(n: int)" in value(client, URI, 2, 7)
        assert "alpha(n: int)" in value(client, URI, 0, 5)
    assert client.child_faults() == faults, "キャッシュがあるのに fork しています"

    # 別の文書の解析は、先の文書の結果を壊さない
    assert client.open_and_check(OTHER, SECOND) == []
    faults = client.child_faults()
    assert client.semantic_tokens(URI) == tokens_first
    assert "beta(s: str)" in value(client, OTHER, 3, 7)
    assert "alpha(n: int)" in value(client, URI, 2, 7)
    assert client.child_faults() == faults

    # 編集すると結果が入れ替わる（診断の受信を待たずに要求しても新しい本文に答える）
    client.change(URI, SECOND, 2)
    assert "beta(s: str)" in value(client, URI, 3, 7)
    assert client.semantic_tokens(URI) == client.semantic_tokens(OTHER)
    assert client.wait_diagnostics(URI)["version"] == 2

    # カーソル位置を調べる仮の解析は、同じ版のホバー・トークンを置き換えない
    assert any(item["label"] == "beta" for item in client.completion(URI, 3, 8)["items"])
    assert client.signature_help(URI, 3, 11)["signatures"][0]["label"] == "def beta(s: str) -> str"
    faults = client.child_faults()
    assert "beta(s: str)" in value(client, URI, 3, 7)
    assert client.semantic_tokens(URI) == client.semantic_tokens(OTHER)
    assert client.child_faults() == faults

    # 閉じた文書には答えない
    client.notify("textDocument/didClose", {"textDocument": {"uri": URI}})
    assert client.hover(URI, 3, 7) is None
    assert client.semantic_tokens(URI) == []
    assert client.open_and_check(URI, FIRST) == []
    assert client.semantic_tokens(URI) == tokens_first
    assert "alpha(n: int)" in value(client, URI, 2, 7)

print("lsp cache: passed")
