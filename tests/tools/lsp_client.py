#!/usr/bin/env python3
"""spell-lsp を stdio で駆動する最小の JSON-RPC クライアント（テスト用）。

サーバーを起動し、Content-Length の枠付け・送信・応答の待ち合わせを引き受ける。
位置のエンコーディング（utf-8 / utf-16）は initialize で交渉する。
"""
import json
import os
import select
import subprocess
import time
from pathlib import Path

SERVER = Path(__file__).resolve().parents[2] / "src" / "spell-lsp"


class LspClient:
    def __init__(self, encodings=None, cwd=None, timeout=30.0, server=None, env=None,
                 signature_offsets=False, capabilities=None, options=None):
        self.timeout = timeout
        self.proc = subprocess.Popen([str(server or SERVER)], stdin=subprocess.PIPE, env=env,
                                     stdout=subprocess.PIPE, cwd=cwd)
        self.buf = b""
        self.next_id = 1
        self.notifications = []
        caps = {}
        if encodings is not None:
            caps = {"general": {"positionEncodings": encodings}}
        if signature_offsets:
            caps["textDocument"] = {"signatureHelp": {"signatureInformation": {
                "parameterInformation": {"labelOffsetSupport": True},
            }}}
        caps.update(capabilities or {})
        params = {"capabilities": caps}
        if options is not None:
            params["initializationOptions"] = options
        self.init = self.request("initialize", params)

    # --- 送受信 ---
    def _send(self, message):
        body = json.dumps(message).encode()
        self.proc.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        self.proc.stdin.flush()

    def _read_message(self, deadline):
        fd = self.proc.stdout.fileno()
        while True:
            sep = self.buf.find(b"\r\n\r\n")
            if sep >= 0:
                length = int(self.buf[:sep].split(b":", 1)[1])
                if len(self.buf) >= sep + 4 + length:
                    body = self.buf[sep + 4:sep + 4 + length]
                    self.buf = self.buf[sep + 4 + length:]
                    # JSON は正しい UTF-8 で送ること（厳格なクライアントは切断する）
                    return json.loads(body.decode("utf-8"))
            left = deadline - time.monotonic()
            if left <= 0:
                return None
            ready, _, _ = select.select([fd], [], [], left)
            if not ready:
                return None
            chunk = os.read(fd, 65536)
            if not chunk:
                return None
            self.buf += chunk

    def notify(self, method, params=None):
        message = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            message["params"] = params
        self._send(message)

    def request(self, method, params=None):
        ident = self.next_id
        self.next_id += 1
        message = {"jsonrpc": "2.0", "id": ident, "method": method}
        if params is not None:
            message["params"] = params
        self._send(message)
        deadline = time.monotonic() + self.timeout
        while True:
            reply = self._read_message(deadline)
            assert reply is not None, f"{method}: 応答がありません（タイムアウト）"
            if reply.get("id") == ident and "method" not in reply:
                return reply
            self.notifications.append(reply)

    def wait_diagnostics(self, uri, count=1, timeout=None):
        """uri の publishDiagnostics を count 回受け取り、最後の params を返す。"""
        deadline = time.monotonic() + (timeout or self.timeout)
        got = None
        seen = 0
        while seen < count:
            for i, n in enumerate(self.notifications):
                if n.get("method") == "textDocument/publishDiagnostics" \
                        and n["params"]["uri"] == uri:
                    got = n["params"]
                    del self.notifications[i]
                    seen += 1
                    break
            else:
                message = self._read_message(deadline)
                assert message is not None, "publishDiagnostics がありません（タイムアウト）"
                self.notifications.append(message)
        return got

    # --- 文書 ---
    def open(self, uri, text, version=1):
        self.notify("textDocument/didOpen", {"textDocument": {
            "uri": uri, "languageId": "spell", "version": version, "text": text}})

    def change(self, uri, text, version):
        self.notify("textDocument/didChange", {
            "textDocument": {"uri": uri, "version": version},
            "contentChanges": [{"text": text}]})

    def open_and_check(self, uri, text, version=1):
        self.open(uri, text, version)
        return self.wait_diagnostics(uri)["diagnostics"]

    def hover(self, uri, line, character):
        reply = self.request("textDocument/hover", {
            "textDocument": {"uri": uri}, "position": {"line": line, "character": character}})
        return reply.get("result")

    def _position_request(self, method, uri, line, character, **extra):
        params = {"textDocument": {"uri": uri}, "position": {"line": line, "character": character}}
        params.update(extra)
        reply = self.request(method, params)
        assert "error" not in reply, reply
        return reply.get("result")

    def completion(self, uri, line, character, trigger=None):
        context = {"triggerKind": 2, "triggerCharacter": trigger} if trigger else {"triggerKind": 1}
        return self._position_request("textDocument/completion", uri, line, character,
                                      context=context)

    def signature_help(self, uri, line, character):
        return self._position_request("textDocument/signatureHelp", uri, line, character)

    def semantic_tokens(self, uri):
        reply = self.request("textDocument/semanticTokens/full", {"textDocument": {"uri": uri}})
        return reply["result"]["data"]

    def child_faults(self):
        """サーバーが回収し終えた子プロセスの累積ページフォルト数。

        解析のために fork すると増えるので、要求の前後で変わらなければ
        fork せずに答えたことが分かる（Linux の /proc/<pid>/stat の cminflt）。
        """
        stat = Path("/proc", str(self.proc.pid), "stat").read_text()
        return int(stat[stat.rindex(")") + 2:].split()[8])

    def close(self):
        try:
            self.request("shutdown")
            self.notify("exit")
            self.proc.stdin.close()
            self.proc.wait(timeout=10)
        finally:
            if self.proc.poll() is None:
                self.proc.kill()
                self.proc.wait()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


CURSOR = "‸"


def mark(source, encoding):
    """本文中の印 ‸ を取り除き、(本文, 行, 列) を返す。列は encoding の単位。"""
    offset = source.index(CURSOR)
    text = source[:offset] + source[offset + len(CURSOR):]
    before = source[:offset]
    line_start = before.rfind("\n") + 1
    return text, before.count("\n"), col_units(before[line_start:], encoding)


def col_units(text, encoding):
    """文字列 text の列幅（encoding: utf-8 はバイト、utf-16 は UTF-16 単位）。"""
    if encoding == "utf-8":
        return len(text.encode("utf-8"))
    return len(text.encode("utf-16-le")) // 2


def position_offset(text, position, encoding):
    """LSP の位置（行と encoding 単位の列）を text の文字の位置にする。"""
    lines = text.split("\n")
    line = position["line"]
    start = sum(len(t) + 1 for t in lines[:line])
    column = position["character"]
    for i in range(len(lines[line]) + 1):
        if col_units(lines[line][:i], encoding) == column:
            return start + i
    raise AssertionError(f"列が行の外か文字の途中です: {position}")


def apply_edits(text, edits, encoding):
    """TextEdit の並びを適用した本文を返す（範囲は重ならないこと）。"""
    spans = sorted(((position_offset(text, e["range"]["start"], encoding),
                     position_offset(text, e["range"]["end"], encoding), e["newText"])
                    for e in edits), reverse=True)
    previous = len(text)
    for start, end, new in spans:
        assert start <= end <= previous, ("編集が重なっています", edits)
        text = text[:start] + new + text[end:]
        previous = start
    return text
