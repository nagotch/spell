#!/usr/bin/env python3
"""MCP server (stdio JSON-RPC 2.0) for writing, checking, and running spell code.

Zero external dependencies (Python 3 standard library only).

Tools provided:
  - spell_list_references: List docs/lib/*.html reference pages with summaries.
  - spell_search_reference: Search ONLY src/prelude.sp, src/std/*.sp and docs/lib/*.html
    (explicitly excludes docs/language-design.md).
  - spell_read_reference: Read a docs/lib/<name>.html page (plain text) or a
    line range of src/prelude.sp or src/std/*.sp.
  - spell_check: Run spell-lsp diagnostics and optionally verify compilation
    with `spell -S`.
  - spell_run: Execute spell source code with optional stdin, args, timeout.
  - spell_hover: Query spell-lsp hover (complexity report) and symbol token
    info at a 0-based (line, character) position.

Environment variables:
  - SPELL_BIN: Path to spell compiler binary (default: <repo>/src/spell).
  - SPELL_LSP_BIN: Path to spell-lsp binary (default: <repo>/src/spell-lsp).
  - SPELL_REPO_ROOT: Override repository root directory.
"""

import json
import os
import re
import select
import shutil
import subprocess
import sys
import tempfile
import time
from html.parser import HTMLParser
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

SERVER_NAME = "spell-mcp"
SERVER_VERSION = "0.2.0"
# 2026-07-28 以降は initialize が無く、各リクエストの _meta が版を名乗る。
# それより前のクライアント向けに initialize も残す（仕様の dual-era サーバー）。
MODERN_PROTOCOL_VERSIONS = ["2026-07-28"]
LEGACY_PROTOCOL_VERSIONS = ["2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"]
META_PREFIX = "io.modelcontextprotocol/"
SERVER_INFO = {"name": SERVER_NAME, "version": SERVER_VERSION}

REPO_ROOT = Path(
    os.environ.get("SPELL_REPO_ROOT", Path(__file__).resolve().parents[2])
).resolve()
PRELUDE_PATH = REPO_ROOT / "src" / "prelude.sp"
DOCS_LIB_DIR = REPO_ROOT / "docs" / "lib"

SEVERITY_NAMES = {
    1: "error",
    2: "warning",
    3: "information",
    4: "hint",
}


def resolve_binary(env_name: str, default_name: str) -> str:
    override = os.environ.get(env_name)
    if override:
        return override
    local = REPO_ROOT / "src" / default_name
    if local.exists():
        return str(local)
    found = shutil.which(default_name)
    if found:
        return found
    return str(local)


def spell_bin() -> str:
    return resolve_binary("SPELL_BIN", "spell")


def spell_lsp_bin() -> str:
    return resolve_binary("SPELL_LSP_BIN", "spell-lsp")


# ===== HTML extraction for docs/lib/*.html =====

HEADING_TAGS = {"h1", "h2", "h3", "h4", "h5", "h6"}
BLOCK_TAGS = HEADING_TAGS | {
    "br", "dd", "details", "div", "dt", "figcaption", "figure", "li", "p", "pre",
    "section", "summary", "table", "td", "th", "tr",
}


def compact_ws(text: str) -> str:
    return " ".join(text.split())


class DocPageParser(HTMLParser):
    """Extract clean readable text and searchable entries from docs/lib/*.html."""

    def __init__(self, rel_path: str) -> None:
        super().__init__(convert_charrefs=True)
        self.rel_path = rel_path
        self.in_main = False
        self.in_title = False
        self.in_pre = False
        self.in_lede = False
        self.skip_stack: List[str] = []
        self.title_parts: List[str] = []
        self.lede_parts: List[str] = []
        self.text_parts: List[str] = []
        self.current_anchor = ""
        self.current_heading = ""
        self.capture_tag: Optional[str] = None
        self.capture_anchor: Optional[str] = None
        self.capture_parts: List[str] = []
        self.section_parts: List[str] = []
        self.entries: List[Dict[str, str]] = []

    def _flush_section(self) -> None:
        body = compact_ws("".join(self.section_parts))
        if body:
            self.entries.append(
                {
                    "source": self.rel_path,
                    "anchor": self.current_anchor,
                    "heading": self.current_heading,
                    "text": body,
                }
            )
        self.section_parts = []

    def handle_starttag(self, tag: str, attrs: List[Tuple[str, Optional[str]]]) -> None:
        attr_map = {k: v for k, v in attrs}
        if tag == "title":
            self.in_title = True
        if tag == "main":
            self.in_main = True
            return
        if not self.in_main:
            return
        if tag in {"script", "style"}:
            self.skip_stack.append(tag)
            return
        if self.skip_stack:
            return
        if tag == "p" and "lede" in (attr_map.get("class") or "").split():
            self.in_lede = True
        if tag == "pre":
            self.in_pre = True
            self.text_parts.append("\n```\n")
        if tag in HEADING_TAGS:
            if tag != "h1":
                self._flush_section()
            self.capture_tag = tag
            self.capture_anchor = attr_map.get("id") or ""
            self.capture_parts = []
            level = int(tag[1])
            self.text_parts.append("\n" + "#" * level + " ")
        elif tag == "tr":
            if attr_map.get("id"):
                self.capture_tag = tag
                self.capture_anchor = attr_map.get("id") or ""
                self.capture_parts = []
            self.text_parts.append("\n")
        elif tag in {"li"}:
            self.text_parts.append("\n- ")
        elif tag in {"td", "th"}:
            self.text_parts.append(" | ")
        elif tag in {"p", "br", "div", "section", "figcaption", "figure", "dt", "dd",
                     "details", "summary"}:
            self.text_parts.append("\n")
        if tag in BLOCK_TAGS:
            self.section_parts.append(" ")

    def handle_data(self, data: str) -> None:
        if self.in_title:
            self.title_parts.append(data)
        if not self.in_main or self.skip_stack:
            return
        if self.in_lede:
            self.lede_parts.append(data)
        if self.in_pre:
            self.text_parts.append(data)
        else:
            self.text_parts.append(data)
        self.section_parts.append(data)
        if self.capture_tag is not None:
            self.capture_parts.append(data)

    def handle_endtag(self, tag: str) -> None:
        if tag == "title":
            self.in_title = False
        if not self.in_main:
            return
        if self.skip_stack:
            if tag == self.skip_stack[-1]:
                self.skip_stack.pop()
            return
        if tag == "p" and self.in_lede:
            self.in_lede = False
        if tag == "pre":
            self.in_pre = False
            self.text_parts.append("\n```\n")
        if self.capture_tag == tag:
            label = compact_ws("".join(self.capture_parts))
            if tag == "tr" and self.capture_anchor:
                self.entries.append(
                    {
                        "source": self.rel_path,
                        "anchor": self.capture_anchor,
                        "heading": self.capture_anchor.removeprefix("m-"),
                        "text": label,
                    }
                )
            elif tag in HEADING_TAGS:
                if self.capture_anchor:
                    self.current_anchor = self.capture_anchor
                self.current_heading = label
            self.capture_tag = None
            self.capture_anchor = None
            self.capture_parts = []
        if tag in HEADING_TAGS or tag in {"p", "tr", "figure", "table"}:
            self.text_parts.append("\n")
        if tag in BLOCK_TAGS:
            self.section_parts.append(" ")
        if tag == "main":
            self._flush_section()
            self.in_main = False

    def title(self) -> str:
        return compact_ws("".join(self.title_parts))

    def lede(self) -> str:
        return compact_ws("".join(self.lede_parts))

    def plain_text(self) -> str:
        raw = "".join(self.text_parts)
        lines = [line.rstrip() for line in raw.splitlines()]
        cleaned: List[str] = []
        blank_count = 0
        for line in lines:
            if not line.strip():
                blank_count += 1
                if blank_count <= 1:
                    cleaned.append("")
            else:
                blank_count = 0
                cleaned.append(line)
        return "\n".join(cleaned).strip()


def parse_doc_file(path: Path) -> DocPageParser:
    rel = f"docs/lib/{path.name}"
    parser = DocPageParser(rel)
    parser.feed(path.read_text(encoding="utf-8"))
    parser.close()
    return parser


def list_doc_files() -> List[Path]:
    if not DOCS_LIB_DIR.is_dir():
        return []
    return sorted(DOCS_LIB_DIR.glob("*.html"))


# ===== Reference tools =====

def list_std_sources() -> List[Path]:
    """prelude.sp と、その定義本体を持つ src/std/*.sp。"""
    files = [PRELUDE_PATH] if PRELUDE_PATH.is_file() else []
    return files + sorted((PRELUDE_PATH.parent / "std").glob("*.sp"))


def source_name(path: Path) -> str:
    return "src/" + path.relative_to(PRELUDE_PATH.parent).as_posix()

def tool_list_references() -> Dict[str, Any]:
    pages = []
    for path in list_doc_files():
        if path.name == "index.html":
            continue
        parsed = parse_doc_file(path)
        pages.append(
            {
                "name": path.stem,
                "path": f"docs/lib/{path.name}",
                "title": parsed.title(),
                "summary": parsed.lede(),
            }
        )
    prelude_lines = 0
    if PRELUDE_PATH.is_file():
        prelude_lines = len(PRELUDE_PATH.read_text(encoding="utf-8").splitlines())
    return {
        "sources": ["src/prelude.sp", "src/std/*.sp", "docs/lib/*.html"],
        "excluded": ["docs/language-design.md"],
        "prelude": {
            "path": "src/prelude.sp",
            "lines": prelude_lines,
        },
        "std": [
            {"path": source_name(f), "lines": len(f.read_text(encoding="utf-8").splitlines())}
            for f in list_std_sources() if f != PRELUDE_PATH
        ],
        "docs_lib": pages,
    }


def make_snippet(text: str, terms: List[str], max_len: int = 240) -> str:
    if len(text) <= max_len:
        return text
    lower = text.lower()
    pos = -1
    for term in terms:
        idx = lower.find(term)
        if idx >= 0 and (pos < 0 or idx < pos):
            pos = idx
    if pos < 0:
        return text[:max_len] + "..."
    start = max(0, pos - 60)
    end = min(len(text), start + max_len)
    prefix = "..." if start > 0 else ""
    suffix = "..." if end < len(text) else ""
    return prefix + text[start:end] + suffix


def score_match(haystack: str, query_lower: str, terms: List[str], is_heading: bool) -> int:
    hl = haystack.lower()
    if not all(t in hl for t in terms):
        return 0
    score = 0
    if query_lower in hl:
        score += 10
    if is_heading:
        score += 15
        if hl == query_lower:
            score += 20
        elif hl.startswith(query_lower):
            score += 8
    score += sum(2 for t in terms if t in hl)
    return score


def search_prelude(query_lower: str, terms: List[str]) -> List[Tuple[int, Dict[str, Any]]]:
    results: List[Tuple[int, Dict[str, Any]]] = []
    for path in list_std_sources():
        results.extend(search_source(path, query_lower, terms))
    return results


def search_source(path: Path, query_lower: str, terms: List[str]) -> List[Tuple[int, Dict[str, Any]]]:
    lines = path.read_text(encoding="utf-8").splitlines()
    results: List[Tuple[int, Dict[str, Any]]] = []
    current_class = ""
    def_re = re.compile(r"^\s*(?:value\s+)?(class|def|enum)\s+([A-Za-z_][A-Za-z0-9_]*)")
    for idx, line in enumerate(lines, start=1):
        m = def_re.match(line)
        is_decl = False
        symbol = ""
        if m:
            is_decl = True
            kind, name = m.group(1), m.group(2)
            if kind == "class" and not line.startswith("    "):
                current_class = name
                symbol = f"class {name}"
            elif kind == "def" and line.startswith("    ") and current_class:
                symbol = f"{current_class}.{name}"
            else:
                if not line.startswith("    "):
                    current_class = ""
                symbol = name
        sc = score_match(line, query_lower, terms, is_heading=is_decl)
        if sc <= 0:
            continue
        start = max(0, idx - 2)
        end = min(len(lines), idx + 2)
        context = "\n".join(f"{n}: {lines[n - 1]}" for n in range(start + 1, end + 1))
        results.append(
            (
                sc,
                {
                    "source": source_name(path),
                    "line": idx,
                    "symbol": symbol or (current_class or ""),
                    "snippet": context,
                },
            )
        )
    return results


def search_docs_lib(query_lower: str, terms: List[str]) -> List[Tuple[int, Dict[str, Any]]]:
    results: List[Tuple[int, Dict[str, Any]]] = []
    for path in list_doc_files():
        parsed = parse_doc_file(path)
        for entry in parsed.entries:
            heading = entry["heading"]
            text = entry["text"]
            combined = f"{path.stem} {heading} {text}"
            h_sc = score_match(f"{path.stem} {heading}", query_lower, terms, is_heading=True)
            t_sc = score_match(combined, query_lower, terms, is_heading=False)
            sc = max(h_sc, t_sc)
            if sc <= 0:
                continue
            results.append(
                (
                    sc,
                    {
                        "source": entry["source"],
                        "anchor": entry["anchor"],
                        "heading": heading or path.stem,
                        "snippet": make_snippet(text, terms),
                    },
                )
            )
    return results


def tool_search_reference(
    query: str, scope: str = "all", limit: int = 20
) -> Dict[str, Any]:
    q = (query or "").strip()
    if not q:
        raise ValueError("query は空にできません")
    if scope not in {"all", "prelude", "docs"}:
        raise ValueError("scope は all / prelude / docs のいずれかです")
    limit = max(1, min(int(limit), 100))
    q_lower = q.lower()
    terms = [t for t in q_lower.split() if t]

    scored: List[Tuple[int, Dict[str, Any]]] = []
    searched_sources: List[str] = []
    if scope in {"all", "docs"}:
        searched_sources.append("docs/lib/*.html")
        scored.extend(search_docs_lib(q_lower, terms))
    if scope in {"all", "prelude"}:
        searched_sources.extend(["src/prelude.sp", "src/std/*.sp"])
        scored.extend(search_prelude(q_lower, terms))

    scored.sort(key=lambda item: (-item[0], item[1]["source"], item[1].get("line", 0)))
    matches = [item[1] for item in scored[:limit]]
    return {
        "query": q,
        "scope": scope,
        "searched_sources": searched_sources,
        "excluded": ["docs/language-design.md"],
        "total_matches": len(scored),
        "returned": len(matches),
        "matches": matches,
    }


def tool_read_reference(
    target: str, start_line: int = 1, end_line: int = 200
) -> Dict[str, Any]:
    raw = (target or "").strip()
    if not raw:
        raise ValueError("target は空にできません")
    if "language-design" in raw or ".." in Path(raw).parts:
        raise ValueError("参照できるのは src/prelude.sp、src/std/*.sp、docs/lib/*.html のみです")

    normalized = raw.replace("\\", "/").lstrip("./")
    sources = {source_name(f): f for f in list_std_sources()}
    key = "src/prelude.sp" if normalized in {"prelude", "prelude.sp"} else normalized
    if key.startswith("std/"):
        key = f"src/{key}"
    if key in sources:
        lines = sources[key].read_text(encoding="utf-8").splitlines()
        total = len(lines)
        s = max(1, int(start_line))
        e = min(total, max(s, int(end_line)))
        # Keep response bounded
        if e - s + 1 > 500:
            e = s + 499
        body = "\n".join(f"{n}: {lines[n - 1]}" for n in range(s, e + 1))
        return {
            "source": key,
            "start_line": s,
            "end_line": e,
            "total_lines": total,
            "content": body,
        }

    if normalized.startswith("docs/lib/"):
        filename = normalized[len("docs/lib/"):]
    else:
        filename = normalized
    if "/" in filename:
        raise ValueError("参照できるのは src/prelude.sp、src/std/*.sp、docs/lib/*.html のみです")
    if not filename.endswith(".html"):
        filename = f"{filename}.html"
    path = (DOCS_LIB_DIR / filename).resolve()
    if path.parent != DOCS_LIB_DIR.resolve() or not path.is_file():
        raise FileNotFoundError(f"docs/lib に見つかりません: {filename}")
    parsed = parse_doc_file(path)
    return {
        "source": f"docs/lib/{path.name}",
        "title": parsed.title(),
        "summary": parsed.lede(),
        "content": parsed.plain_text(),
    }


# ===== LSP client wrapper =====

class LspSession:
    def __init__(self, binary: str) -> None:
        self.binary = binary
        self.proc: Optional[subprocess.Popen] = None
        self.buffer = b""
        self.next_id = 1

    def __enter__(self) -> "LspSession":
        if not Path(self.binary).exists():
            raise FileNotFoundError(
                f"spell-lsp が見つかりません: {self.binary} (make -C src でビルドしてください)"
            )
        self.proc = subprocess.Popen(
            [self.binary],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self.request(
            "initialize",
            {
                "capabilities": {
                    "general": {"positionEncodings": ["utf-8"]},
                }
            },
        )
        self.notify("initialized", {})
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        if not self.proc:
            return
        try:
            self.request("shutdown", None, timeout=5)
            self.notify("exit", None)
        except Exception:
            pass
        try:
            self.proc.wait(timeout=3)
        except Exception:
            self.proc.kill()
            self.proc.wait(timeout=3)

    def _send(self, obj: Dict[str, Any]) -> None:
        assert self.proc and self.proc.stdin
        body = json.dumps(obj).encode("utf-8")
        frame = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body
        self.proc.stdin.write(frame)
        self.proc.stdin.flush()

    def _read_message(self, timeout: float = 30.0) -> Dict[str, Any]:
        assert self.proc and self.proc.stdout
        deadline = time.monotonic() + timeout
        while True:
            header, sep, rest = self.buffer.partition(b"\r\n\r\n")
            if sep:
                length: Optional[int] = None
                for line in header.split(b"\r\n"):
                    if line.lower().startswith(b"content-length:"):
                        length = int(line.split(b":", 1)[1].strip())
                if length is not None and len(rest) >= length:
                    body = rest[:length]
                    self.buffer = rest[length:]
                    return json.loads(body.decode("utf-8"))
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("spell-lsp から応答がありません")
            ready, _, _ = select.select([self.proc.stdout], [], [], min(remaining, 1.0))
            if ready:
                chunk = os.read(self.proc.stdout.fileno(), 65536)
                if not chunk:
                    raise EOFError("spell-lsp が終了しました")
                self.buffer += chunk

    def notify(self, method: str, params: Any) -> None:
        self._send({"jsonrpc": "2.0", "method": method, "params": params})

    def request(self, method: str, params: Any, timeout: float = 30.0) -> Any:
        req_id = self.next_id
        self.next_id += 1
        self._send({"jsonrpc": "2.0", "id": req_id, "method": method, "params": params})
        while True:
            msg = self._read_message(timeout=timeout)
            if msg.get("id") == req_id:
                if "error" in msg:
                    raise RuntimeError(f"LSP error: {msg['error']}")
                return msg.get("result")

    def open_and_get_diagnostics(
        self, uri: str, source: str, timeout: float = 30.0
    ) -> List[Dict[str, Any]]:
        self.notify(
            "textDocument/didOpen",
            {
                "textDocument": {
                    "uri": uri,
                    "languageId": "spell",
                    "version": 1,
                    "text": source,
                }
            },
        )
        while True:
            msg = self._read_message(timeout=timeout)
            if (
                msg.get("method") == "textDocument/publishDiagnostics"
                and msg.get("params", {}).get("uri") == uri
            ):
                return msg["params"].get("diagnostics", [])


SEMANTIC_TOKEN_TYPES = [
    "class",
    "type",
    "function",
    "method",
    "parameter",
    "variable",
    "property",
    "comment",
]
SEMANTIC_TOKEN_MODIFIERS = ["declaration", "selfRef"]


def decode_token_at(
    data: List[int], target_line: int, target_char: int
) -> Optional[Dict[str, Any]]:
    line = 0
    char = 0
    for i in range(0, len(data) - 4, 5):
        dl, dc, length, token_type, mod_bits = data[i : i + 5]
        if dl > 0:
            line += dl
            char = dc
        else:
            char += dc
        if line == target_line and char <= target_char < char + length:
            tname = (
                SEMANTIC_TOKEN_TYPES[token_type]
                if 0 <= token_type < len(SEMANTIC_TOKEN_TYPES)
                else str(token_type)
            )
            mods = [
                m
                for bit, m in enumerate(SEMANTIC_TOKEN_MODIFIERS)
                if mod_bits & (1 << bit)
            ]
            return {
                "token_type": tname,
                "modifiers": mods,
                "line": line,
                "start_character": char,
                "end_character": char + length,
            }
        if line > target_line:
            break
    return None


def format_diagnostics(raw_diags: List[Dict[str, Any]]) -> List[Dict[str, Any]]:
    out = []
    for d in raw_diags:
        sev = d.get("severity", 1)
        rng = d.get("range", {})
        start = rng.get("start", {})
        end = rng.get("end", {})
        out.append(
            {
                "severity": SEVERITY_NAMES.get(sev, str(sev)),
                "line": start.get("line", 0) + 1,
                "character": start.get("character", 0),
                "end_line": end.get("line", 0) + 1,
                "end_character": end.get("character", 0),
                "message": d.get("message", ""),
                "source": d.get("source", "spell"),
            }
        )
    return out


# ===== Check, Run, Hover tools =====

def tool_check(
    source: str,
    verify_compile: bool = True,
    is_prelude: bool = False,
    timeout: float = 30.0,
) -> Dict[str, Any]:
    uri = "file:///tmp/prelude.sp" if is_prelude else "file:///tmp/spell_mcp_check.sp"
    with LspSession(spell_lsp_bin()) as lsp:
        raw_diags = lsp.open_and_get_diagnostics(uri, source, timeout=timeout)
    diags = format_diagnostics(raw_diags)
    errors = [d for d in diags if d["severity"] == "error"]
    warnings = [d for d in diags if d["severity"] == "warning"]

    result: Dict[str, Any] = {
        "ok": len(errors) == 0,
        "error_count": len(errors),
        "warning_count": len(warnings),
        "diagnostics": diags,
    }

    if verify_compile and not is_prelude:
        compiler = spell_bin()
        if not Path(compiler).exists():
            result["compile_checked"] = False
            result["compile_error"] = (
                f"spell が見つかりません: {compiler} (make -C src でビルドしてください)"
            )
        else:
            with tempfile.TemporaryDirectory(prefix="spell_mcp_") as td:
                src_path = Path(td) / "main.sp"
                out_path = Path(td) / "main"
                src_path.write_text(source, encoding="utf-8")
                try:
                    proc = subprocess.run(
                        [compiler, "-S", "-o", str(out_path), str(src_path)],
                        capture_output=True,
                        text=True,
                        timeout=timeout,
                    )
                    result["compile_checked"] = True
                    result["compile_ok"] = proc.returncode == 0
                    result["compile_exit_code"] = proc.returncode
                    result["compile_stderr"] = proc.stderr
                    if proc.returncode != 0:
                        result["ok"] = False
                except subprocess.TimeoutExpired:
                    result["compile_checked"] = True
                    result["compile_ok"] = False
                    result["compile_stderr"] = f"コンパイルが {timeout} 秒でタイムアウトしました"
                    result["ok"] = False

    return result


def tool_run(
    source: str,
    stdin: str = "",
    args: Optional[List[str]] = None,
    timeout: float = 5.0,
) -> Dict[str, Any]:
    compiler = spell_bin()
    if not Path(compiler).exists():
        raise FileNotFoundError(
            f"spell が見つかりません: {compiler} (make -C src でビルドしてください)"
        )
    clamped_timeout = max(0.1, min(float(timeout), 30.0))
    prog_args = [str(a) for a in (args or [])]

    with tempfile.TemporaryDirectory(prefix="spell_mcp_run_") as td:
        src_path = Path(td) / "main.sp"
        src_path.write_text(source, encoding="utf-8")
        cmd = [compiler, "--timeout", str(clamped_timeout), str(src_path)]
        if prog_args:
            cmd.append("--")
            cmd.extend(prog_args)
        try:
            proc = subprocess.run(
                cmd,
                input=stdin,
                capture_output=True,
                text=True,
                timeout=clamped_timeout + 10.0,
            )
            return {
                "exit_code": proc.returncode,
                "stdout": proc.stdout,
                "stderr": proc.stderr,
                "timed_out": False,
            }
        except subprocess.TimeoutExpired as exc:
            return {
                "exit_code": None,
                "stdout": exc.stdout or "" if isinstance(exc.stdout, str) else (exc.stdout or b"").decode("utf-8", "replace"),
                "stderr": exc.stderr or "" if isinstance(exc.stderr, str) else (exc.stderr or b"").decode("utf-8", "replace"),
                "timed_out": True,
            }


def tool_hover(
    source: str,
    line: int,
    character: int,
    is_prelude: bool = False,
    include_semantic_token: bool = True,
    timeout: float = 30.0,
) -> Dict[str, Any]:
    line = int(line)
    character = int(character)
    if line < 0 or character < 0:
        raise ValueError("line と character は 0 以上（LSP 座標）で指定してください")
    uri = "file:///tmp/prelude.sp" if is_prelude else "file:///tmp/spell_mcp_hover.sp"
    with LspSession(spell_lsp_bin()) as lsp:
        raw_diags = lsp.open_and_get_diagnostics(uri, source, timeout=timeout)
        hover = lsp.request(
            "textDocument/hover",
            {
                "textDocument": {"uri": uri},
                "position": {"line": line, "character": character},
            },
            timeout=timeout,
        )
        token_info = None
        if include_semantic_token:
            sem = lsp.request(
                "textDocument/semanticTokens/full",
                {"textDocument": {"uri": uri}},
                timeout=timeout,
            )
            if isinstance(sem, dict) and isinstance(sem.get("data"), list):
                token_info = decode_token_at(sem["data"], line, character)

    hover_text = None
    if isinstance(hover, dict):
        contents = hover.get("contents")
        if isinstance(contents, dict):
            hover_text = contents.get("value")
        elif isinstance(contents, str):
            hover_text = contents

    return {
        "position": {"line": line, "character": character},
        "hover": hover_text,
        "semantic_token": token_info,
        "note": "spell-lsp の hover は計算量レポートを返します。型シグネチャは spell_search_reference / spell_read_reference も併用してください。",
        "diagnostics": format_diagnostics(raw_diags),
    }


# ===== MCP tool registry & dispatcher =====

TOOLS: List[Dict[str, Any]] = [
    {
        "name": "spell_list_references",
        "description": (
            "docs/lib/*.html のリファレンスページ一覧と概要、および src/prelude.sp と src/std/*.sp の行数を返す。"
            "spell にどんな標準ライブラリ・組み込みがあるか確認するときに使う。"
            "docs/language-design.md は対象外。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {},
            "additionalProperties": False,
        },
    },
    {
        "name": "spell_search_reference",
        "description": (
            "src/prelude.sp、src/std/*.sp、docs/lib/*.html のみを横断検索して機能・書き方・定義を探す。"
            "docs/language-design.md は検索対象に含めない。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "query": {
                    "type": "string",
                    "description": "検索語（スペース区切りで AND 検索）",
                },
                "scope": {
                    "type": "string",
                    "enum": ["all", "prelude", "docs"],
                    "default": "all",
                    "description": "検索対象: all (両方), prelude (src/prelude.sp と src/std/*.sp), docs (docs/lib/*.html)",
                },
                "limit": {
                    "type": "integer",
                    "default": 20,
                    "minimum": 1,
                    "maximum": 100,
                    "description": "最大返却件数",
                },
            },
            "required": ["query"],
            "additionalProperties": False,
        },
    },
    {
        "name": "spell_read_reference",
        "description": (
            "docs/lib/<name>.html の本文（プレーンテキスト化）または src/prelude.sp / src/std/*.sp の指定行範囲を読む。"
            "docs/language-design.md やリポジトリ外は読めない。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "target": {
                    "type": "string",
                    "description": "例: 'str', 'docs/lib/array.html', 'src/std/core.sp'",
                },
                "start_line": {
                    "type": "integer",
                    "default": 1,
                    "minimum": 1,
                    "description": "ソースを読むときの開始行（1始まり）",
                },
                "end_line": {
                    "type": "integer",
                    "default": 200,
                    "minimum": 1,
                    "description": "ソースを読むときの終了行（最大500行/回）",
                },
            },
            "required": ["target"],
            "additionalProperties": False,
        },
    },
    {
        "name": "spell_check",
        "description": (
            "spell ソースコードを spell-lsp で診断し、エラー・警告（行・列・重大度・メッセージ）を返す。"
            "既定では `spell -S` でもコンパイル確認を行う。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "source": {
                    "type": "string",
                    "description": "チェックする spell ソースコード",
                },
                "verify_compile": {
                    "type": "boolean",
                    "default": True,
                    "description": "true の場合 `spell -S` でもコンパイル確認する",
                },
                "is_prelude": {
                    "type": "boolean",
                    "default": False,
                    "description": "prelude.sp 自身をチェックする場合に true",
                },
            },
            "required": ["source"],
            "additionalProperties": False,
        },
    },
    {
        "name": "spell_run",
        "description": (
            "spell ソースコードを一時ファイルに書いて実行し、標準出力・標準エラー・終了コードを返す。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "source": {
                    "type": "string",
                    "description": "実行する spell ソースコード",
                },
                "stdin": {
                    "type": "string",
                    "default": "",
                    "description": "標準入力に渡す文字列",
                },
                "args": {
                    "type": "array",
                    "items": {"type": "string"},
                    "default": [],
                    "description": "プログラム引数（`--` の後ろに渡す）",
                },
                "timeout": {
                    "type": "number",
                    "default": 5,
                    "minimum": 0.1,
                    "maximum": 30,
                    "description": "実行タイムアウト秒（0.1〜30）",
                },
            },
            "required": ["source"],
            "additionalProperties": False,
        },
    },
    {
        "name": "spell_hover",
        "description": (
            "spell-lsp の textDocument/hover（計算量レポート）と semanticTokens（トークン種別）を"
            "0始まりの (line, character) 位置で取得する。"
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "source": {
                    "type": "string",
                    "description": "対象の spell ソースコード",
                },
                "line": {
                    "type": "integer",
                    "minimum": 0,
                    "description": "0始まりの行番号",
                },
                "character": {
                    "type": "integer",
                    "minimum": 0,
                    "description": "0始まりの UTF-8 バイト列番号",
                },
                "is_prelude": {
                    "type": "boolean",
                    "default": False,
                    "description": "prelude.sp 自身を対象にする場合に true",
                },
                "include_semantic_token": {
                    "type": "boolean",
                    "default": True,
                    "description": "指定位置の semantic token 種別も返す",
                },
            },
            "required": ["source", "line", "character"],
            "additionalProperties": False,
        },
    },
]


def call_tool(name: str, arguments: Dict[str, Any]) -> Dict[str, Any]:
    if name == "spell_list_references":
        return tool_list_references()
    if name == "spell_search_reference":
        return tool_search_reference(
            query=arguments.get("query", ""),
            scope=arguments.get("scope", "all"),
            limit=arguments.get("limit", 20),
        )
    if name == "spell_read_reference":
        return tool_read_reference(
            target=arguments.get("target", ""),
            start_line=arguments.get("start_line", 1),
            end_line=arguments.get("end_line", 200),
        )
    if name == "spell_check":
        if "source" not in arguments:
            raise ValueError("source は必須です")
        return tool_check(
            source=arguments["source"],
            verify_compile=arguments.get("verify_compile", True),
            is_prelude=arguments.get("is_prelude", False),
        )
    if name == "spell_run":
        if "source" not in arguments:
            raise ValueError("source は必須です")
        return tool_run(
            source=arguments["source"],
            stdin=arguments.get("stdin", ""),
            args=arguments.get("args"),
            timeout=arguments.get("timeout", 5.0),
        )
    if name == "spell_hover":
        for key in ("source", "line", "character"):
            if key not in arguments:
                raise ValueError(f"{key} は必須です")
        return tool_hover(
            source=arguments["source"],
            line=arguments["line"],
            character=arguments["character"],
            is_prelude=arguments.get("is_prelude", False),
            include_semantic_token=arguments.get("include_semantic_token", True),
        )
    raise AssertionError(f"TOOLS にあるのに未実装です: {name}")


# ===== MCP stdio server loop =====

def write_json(obj: Dict[str, Any]) -> None:
    sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
    sys.stdout.flush()


def respond_ok(req_id: Any, result: Any) -> None:
    write_json({"jsonrpc": "2.0", "id": req_id, "result": result})


def respond_err(req_id: Any, code: int, message: str, data: Any = None) -> None:
    error = {"code": code, "message": message}
    if data is not None:
        error["data"] = data
    write_json({"jsonrpc": "2.0", "id": req_id, "error": error})


def handle_message(msg: Dict[str, Any]) -> None:
    method = msg.get("method")
    req_id = msg.get("id")
    params = msg.get("params") or {}

    if not isinstance(method, str) or not isinstance(params, dict):
        if req_id is not None:
            respond_err(req_id, -32600, "Invalid Request")
        return

    # Notifications have no id.
    # ponytail: 逐次処理なので notifications/cancelled は無視する。
    # 実行は最長 30 秒で打ち切られる。並行実行が要るならスレッドにする。
    if req_id is None:
        return

    meta = params.get("_meta")
    meta = meta if isinstance(meta, dict) else {}
    version = meta.get(META_PREFIX + "protocolVersion")
    modern = version is not None or method == "server/discover"

    def reply(result: Dict[str, Any]) -> None:
        if modern:
            result = {
                "resultType": "complete",
                **result,
                "_meta": {META_PREFIX + "serverInfo": SERVER_INFO},
            }
        respond_ok(req_id, result)

    if modern:
        if not isinstance(version, str) or not isinstance(
            meta.get(META_PREFIX + "clientCapabilities"), dict
        ):
            respond_err(req_id, -32602, "Invalid params: missing required _meta fields")
            return
        if version not in MODERN_PROTOCOL_VERSIONS:
            respond_err(
                req_id,
                -32022,
                "Unsupported protocol version",
                {"supported": MODERN_PROTOCOL_VERSIONS, "requested": version},
            )
            return

    # tools はプロセス内で変わらない
    cache = {"ttlMs": 3600000, "cacheScope": "public"} if modern else {}

    if method == "server/discover":
        reply(
            {
                "supportedVersions": MODERN_PROTOCOL_VERSIONS,
                "capabilities": {"tools": {}},
                **cache,
            }
        )
    elif method == "initialize" and not modern:
        requested = params.get("protocolVersion")
        reply(
            {
                "protocolVersion": requested
                if requested in LEGACY_PROTOCOL_VERSIONS
                else LEGACY_PROTOCOL_VERSIONS[0],
                "capabilities": {"tools": {}},
                "serverInfo": SERVER_INFO,
            }
        )
    elif method == "ping" and not modern:
        reply({})
    elif method == "tools/list":
        reply({"tools": TOOLS, **cache})
    elif method == "tools/call":
        name = params.get("name")
        arguments = params.get("arguments", {})
        if not isinstance(name, str) or not isinstance(arguments, dict):
            respond_err(req_id, -32602, "Invalid tools/call params")
            return
        if name not in {t["name"] for t in TOOLS}:
            respond_err(req_id, -32602, f"Unknown tool: {name}")
            return
        try:
            text = json.dumps(call_tool(name, arguments), ensure_ascii=False, indent=2)
            is_error = False
        except Exception as exc:
            text = json.dumps(
                {"error": f"{type(exc).__name__}: {exc}"}, ensure_ascii=False
            )
            is_error = True
        reply({"content": [{"type": "text", "text": text}], "isError": is_error})
    else:
        respond_err(req_id, -32601, f"Method not found: {method}")


def main() -> int:
    for line in sys.stdin:
        raw = line.strip()
        if not raw:
            continue
        try:
            msg = json.loads(raw)
        except json.JSONDecodeError as exc:
            respond_err(None, -32700, f"Parse error: {exc}")
            continue
        if isinstance(msg, dict):
            handle_message(msg)
        else:
            respond_err(None, -32600, "Invalid Request")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
