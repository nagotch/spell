#!/usr/bin/env python3
"""End-to-end smoke test for tools/mcp/spell_mcp.py over stdio JSON-RPC 2.0."""

import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
SERVER = HERE / "spell_mcp.py"


def main() -> int:
    proc = subprocess.Popen(
        [sys.executable, str(SERVER)],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    assert proc.stdin and proc.stdout
    next_id = 1
    failures = 0

    def send(obj):
        proc.stdin.write(json.dumps(obj, ensure_ascii=False) + "\n")
        proc.stdin.flush()

    def request(method, params=None):
        nonlocal next_id
        rid = next_id
        next_id += 1
        send({"jsonrpc": "2.0", "id": rid, "method": method, "params": params or {}})
        line = proc.stdout.readline()
        if not line:
            raise RuntimeError("MCP server closed stdout unexpectedly")
        resp = json.loads(line)
        assert resp.get("id") == rid, f"id mismatch: {resp}"
        return resp

    def call_tool(name, args=None):
        resp = request("tools/call", {"name": name, "arguments": args or {}})
        assert "result" in resp, f"tool error response: {resp}"
        res = resp["result"]
        text = res["content"][0]["text"]
        return res.get("isError", False), json.loads(text)

    def check(label, cond, detail=""):
        nonlocal failures
        if cond:
            print(f"PASS: {label}")
        else:
            failures += 1
            print(f"FAIL: {label} {detail}")

    try:
        # 1. Initialize & list tools
        init = request("initialize", {"protocolVersion": "2024-11-05", "capabilities": {}})
        check(
            "initialize returns serverInfo",
            init.get("result", {}).get("serverInfo", {}).get("name") == "spell-mcp",
            init,
        )
        send({"jsonrpc": "2.0", "method": "notifications/initialized"})

        tools_resp = request("tools/list")
        names = {t["name"] for t in tools_resp.get("result", {}).get("tools", [])}
        expected = {
            "spell_list_references",
            "spell_search_reference",
            "spell_read_reference",
            "spell_check",
            "spell_run",
            "spell_hover",
        }
        check("tools/list contains all tools", expected.issubset(names), names)

        # 2. List references
        is_err, listing = call_tool("spell_list_references")
        check(
            "spell_list_references succeeds",
            not is_err and len(listing.get("docs_lib", [])) > 10 and listing["prelude"]["lines"] > 0,
            listing,
        )

        # 3. Search reference (never includes language-design.md)
        is_err, sr = call_tool("spell_search_reference", {"query": "abs", "limit": 10})
        check(
            "spell_search_reference finds abs",
            not is_err
            and sr.get("returned", 0) > 0
            and all("language-design" not in m["source"] for m in sr["matches"]),
            sr,
        )

        is_err, sr_prelude = call_tool(
            "spell_search_reference", {"query": "def __init__", "scope": "prelude", "limit": 5}
        )
        check(
            "spell_search_reference prelude scope",
            not is_err
            and sr_prelude.get("returned", 0) > 0
            and all(m["source"].startswith("src/std/") for m in sr_prelude["matches"]),
            sr_prelude,
        )

        # 4. Read reference & block language-design.md
        is_err, doc = call_tool("spell_read_reference", {"target": "abs"})
        check("spell_read_reference reads docs/lib/abs.html", not is_err and "def abs" in doc.get("content", ""), doc)

        is_err, pre = call_tool(
            "spell_read_reference", {"target": "src/prelude.sp", "start_line": 1, "end_line": 5}
        )
        check("spell_read_reference reads prelude lines", not is_err and "1: " in pre.get("content", ""), pre)

        is_err, std = call_tool(
            "spell_read_reference", {"target": "src/std/core.sp", "start_line": 1, "end_line": 5}
        )
        check("spell_read_reference reads std lines", not is_err and std.get("source") == "src/std/core.sp", std)

        is_err, blocked = call_tool("spell_read_reference", {"target": "docs/language-design.md"})
        check("spell_read_reference blocks language-design.md", is_err, blocked)

        # 5. Check valid & invalid source
        valid_src = (
            "def solve(n: int) -> int {\n"
            "    s = 0;\n"
            "    i = 0;\n"
            "    while i < n {\n"
            "        s += i;\n"
            "        i += 1;\n"
            "    }\n"
            "    return s;\n"
            "}\n"
            "def main() {\n"
            "    print(solve(read_int()));\n"
            "}\n"
        )
        is_err, chk_ok = call_tool("spell_check", {"source": valid_src})
        check(
            "spell_check passes valid source",
            not is_err and chk_ok.get("ok") is True and chk_ok.get("compile_ok") is True,
            chk_ok,
        )

        bad_src = "def main() {\n    x: int = 1 < 2;\n}\n"
        is_err, chk_bad = call_tool("spell_check", {"source": bad_src})
        check(
            "spell_check reports type error and warning",
            not is_err
            and chk_bad.get("ok") is False
            and chk_bad.get("error_count", 0) >= 1
            and chk_bad.get("warning_count", 0) >= 1,
            chk_bad,
        )

        # 6. Run source with stdin
        is_err, run_res = call_tool("spell_run", {"source": valid_src, "stdin": "10\n"})
        check(
            "spell_run executes with stdin",
            not is_err and run_res.get("exit_code") == 0 and run_res.get("stdout", "").strip() == "45",
            run_res,
        )

        # 7. Hover & semantic token
        is_err, hov = call_tool("spell_hover", {"source": valid_src, "line": 0, "character": 4})
        check(
            "spell_hover returns complexity and token info",
            not is_err
            and isinstance(hov.get("hover"), str)
            and "solve" in hov["hover"]
            and (hov.get("semantic_token") or {}).get("token_type") == "function",
            hov,
        )

        # 8. Unknown method / tool return JSON-RPC errors
        unknown = request("does/not/exist")
        check("unknown method returns -32601", unknown.get("error", {}).get("code") == -32601, unknown)
        no_tool = request("tools/call", {"name": "nope", "arguments": {}})
        check("unknown tool returns -32602", no_tool.get("error", {}).get("code") == -32602, no_tool)

        # 9. 2026-07-28: stateless requests with _meta
        def meta(version="2026-07-28"):
            return {
                "io.modelcontextprotocol/protocolVersion": version,
                "io.modelcontextprotocol/clientCapabilities": {},
            }

        disc = request("server/discover", {"_meta": meta()}).get("result", {})
        check(
            "server/discover",
            disc.get("resultType") == "complete"
            and disc.get("supportedVersions") == ["2026-07-28"]
            and "tools" in disc.get("capabilities", {})
            and disc.get("ttlMs", -1) >= 0
            and disc.get("cacheScope") == "public",
            disc,
        )
        listed = request("tools/list", {"_meta": meta()}).get("result", {})
        check(
            "modern tools/list has resultType and cache fields",
            listed.get("resultType") == "complete" and "ttlMs" in listed and "cacheScope" in listed,
            listed,
        )
        called = request(
            "tools/call",
            {"_meta": meta(), "name": "spell_run", "arguments": {"source": "print(1)"}},
        ).get("result", {})
        check("modern tools/call", called.get("resultType") == "complete" and not called.get("isError"), called)
        bad_ver = request("tools/list", {"_meta": meta("1900-01-01")}).get("error", {})
        check(
            "unsupported version returns -32022",
            bad_ver.get("code") == -32022 and bad_ver.get("data", {}).get("supported") == ["2026-07-28"],
            bad_ver,
        )
        no_caps = request(
            "tools/list", {"_meta": {"io.modelcontextprotocol/protocolVersion": "2026-07-28"}}
        ).get("error", {})
        check("missing _meta field returns -32602", no_caps.get("code") == -32602, no_caps)
    finally:
        proc.stdin.close()
        proc.wait(timeout=5)

    if failures:
        print(f"\n{failures} failure(s)")
        return 1
    print("\nAll MCP smoke checks passed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
