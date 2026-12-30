#!/usr/bin/env python3
"""解析の時間切れと、連続した編集のまとめ処理。

- 子プロセスの解析が制限時間を超えても、サーバーは固まらず、
  1 行目に診断を返して生き続ける（制限は SPELL_LSP_TIMEOUT_MS で縮める）。
- didChange を連打しても、同じ文書の古い版は解析せず、最後の版の診断が届く。
- didChange の contentChanges は最後の要素を本文として使う。
"""
import os
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from lsp_client import LspClient

URI = "file:///tmp/spell-lsp-robustness.sp"
GOOD = "def f(n: int) -> int:\n    return n + 1\nprint(f(1))\n"
BAD = GOOD + 'zz: int = "oops"\n'


def children_of(pid):
    kids = []
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        try:
            stat = Path("/proc", entry, "stat").read_text()
        except OSError:
            continue
        # "pid (comm) state ppid ..." で comm に空白があり得るので、最後の ")" の後ろを見る
        fields = stat[stat.rindex(")") + 2:].split()
        if int(fields[1]) == pid:
            kids.append(int(entry))
    return kids


# 1. 時間切れ: 1 ミリ秒では必ず間に合わない
env = dict(os.environ, SPELL_LSP_TIMEOUT_MS="1")
with LspClient(["utf-8"], env=env) as client:
    started = time.monotonic()
    diags = client.open_and_check(URI, GOOD)
    assert len(diags) == 1 and "時間切れ" in diags[0]["message"], diags
    assert diags[0]["severity"] == 1, diags
    rng = diags[0]["range"]
    assert rng["start"] == {"line": 0, "character": 0} and rng["end"]["line"] == 0 \
        and rng["end"]["character"] > 0, rng  # 1 行目全体（幅ゼロではない）
    assert client.hover(URI, 2, 6) is None
    tokens = client.request("textDocument/semanticTokens/full", {"textDocument": {"uri": URI}})
    assert tokens["result"] == {"data": []}, tokens
    assert time.monotonic() - started < 10
    time.sleep(0.2)
    assert children_of(client.proc.pid) == [], "時間切れの子プロセスが残っています"
    # サーバーは生きている（続けて応答する）
    again = client.open_and_check(URI, BAD, 2)
    assert "時間切れ" in again[0]["message"], again

# 2. 制限が十分なら、同じ文書が普通に解析される
env = dict(os.environ, SPELL_LSP_TIMEOUT_MS="20000")
with LspClient(["utf-8"], env=env) as client:
    assert client.open_and_check(URI, GOOD) == []
    diags = client.open_and_check(URI, BAD, 2)
    assert [d for d in diags if d["severity"] == 1 and "zz" in d["message"]], diags

# 3. 連続編集のまとめ
with LspClient(["utf-8"]) as client:
    assert client.open_and_check(URI, GOOD) == []
    # 10 回続けて送る（最後だけが型エラーの版）
    for version in range(2, 12):
        client.change(URI, BAD if version == 11 else GOOD, version)
    seen = []
    while True:
        params = client.wait_diagnostics(URI, timeout=30)
        seen.append(params)
        if params["version"] == 11:
            break
    assert [d for d in seen[-1]["diagnostics"] if "zz" in d["message"]], seen[-1]
    # 古い版の診断は後から届かない
    assert all(p["version"] <= 11 for p in seen)
    versions = [p["version"] for p in seen]
    assert versions == sorted(versions), versions
    # 10 回分をそのまま解析していない（先頭の 1 回と、まとめた 1 回が目安）
    assert len(seen) <= 5, versions

    # contentChanges は最後の要素が本文
    client.notify("textDocument/didChange", {
        "textDocument": {"uri": URI, "version": 12},
        "contentChanges": [{"text": GOOD}, {"text": BAD}]})
    params = client.wait_diagnostics(URI)
    assert params["version"] == 12 and [d for d in params["diagnostics"] if "zz" in d["message"]], params

    # 編集に続けて要求を送っても、要求は最新の本文に答え、その版の診断も届く
    client.change(URI, GOOD, 13)
    hover = client.hover(URI, 2, 6)
    assert hover is not None and hover["contents"]["value"].startswith("```spell\ndef f(n: int) -> int"), hover
    params = client.wait_diagnostics(URI)
    assert params["version"] == 13 and params["diagnostics"] == [], params

print("lsp robustness: passed")
