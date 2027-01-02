#!/usr/bin/env python3
"""Build the documentation search index, or check it with --check."""

import argparse
import json
import re
import sys
from html import escape
from html.parser import HTMLParser
from pathlib import Path

sys.dont_write_bytecode = True
from lib_docs_data import PAGES

DOCS = Path(__file__).resolve().parents[1] / "docs"
# 全ページが読み込む共通スクリプト（この順で並ぶ）
SCRIPTS = ("search.js", "site.js")
HEADINGS = {"h1", "h2", "h3", "h4", "h5", "h6"}
BLOCKS = HEADINGS | {
    "br", "dd", "details", "div", "dt", "figcaption", "figure", "li", "p", "pre",
    "section", "summary", "table", "td", "th", "tr",
}


def compact(text):
    return " ".join(text.split())


class Ids(HTMLParser):
    def __init__(self):
        super().__init__()
        self.ids = set()

    def handle_starttag(self, tag, attrs):
        self.ids.update(value for key, value in attrs if key == "id" and value)


class Page(HTMLParser):
    def __init__(self, source, path):
        super().__init__()
        ids = Ids()
        ids.feed(source)
        self.ids = ids.ids
        self.line_offsets = [0] + [m.end() for m in re.finditer("\n", source)]
        self.path = path
        self.in_main = False
        self.seen_main = False
        self.in_title = False
        self.skip = []
        self.title = ""
        self.anchor = ""
        self.heading = ""
        self.parts = []
        self.capture = None
        self.entries = []
        self.edits = []
        self.feed(source)
        self.close()

    def handle_starttag(self, tag, attrs):
        attrs = dict(attrs)
        if tag == "title":
            self.in_title = True
        if tag == "main":
            self.in_main = self.seen_main = True
        if not self.in_main:
            return
        if tag in {"script", "style"} or (tag == "span" and attrs.get("class") == "no"):
            self.skip.append(tag)
        if self.skip:
            return
        if tag in HEADINGS and tag != "h1":
            self.flush()
        if tag in HEADINGS or (tag == "tr" and attrs.get("id")):
            end = self.source_offset() + len(self.get_starttag_text()) - 1
            self.capture = (tag, attrs.get("id"), end, [])
        if tag in BLOCKS:
            self.handle_data(" ")

    def source_offset(self):
        line, column = self.getpos()
        return self.line_offsets[line - 1] + column

    def handle_data(self, data):
        if self.in_title:
            self.title += data
        if self.in_main and not self.skip:
            self.parts.append(data)
            if self.capture:
                self.capture[3].append(data)

    def handle_endtag(self, tag):
        if tag == "title":
            self.in_title = False
        if self.skip:
            if tag == self.skip[-1]:
                self.skip.pop()
            return
        if self.capture and tag == self.capture[0]:
            _, anchor, position, parts = self.capture
            label = compact("".join(parts))
            if tag == "tr":
                method = anchor.removeprefix("m-")
                self.add(anchor, method, label)
            else:
                if not anchor:
                    slug = re.sub(r"[^\w-]+", "-", label.lower()).strip("-")
                    base = f"search-{slug or 'section'}"
                    anchor = base
                    suffix = 2
                    while anchor in self.ids:
                        anchor = f"{base}-{suffix}"
                        suffix += 1
                    self.ids.add(anchor)
                    self.edits.append((position, f' id="{escape(anchor, quote=True)}"'))
                self.anchor, self.heading = anchor, label
            self.capture = None
        if tag in BLOCKS:
            self.handle_data(" ")
        if tag == "main":
            self.flush()
            self.in_main = False

    def add(self, anchor, heading, body):
        url = self.path + (f"#{anchor}" if anchor else "")
        self.entries.append([url, compact(self.title), heading, body])

    def flush(self):
        body = compact("".join(self.parts))
        if body:
            self.add(self.anchor, self.heading, body)
        self.parts.clear()


def read_page(path, source):
    relative_path = path.relative_to(DOCS).as_posix()
    prefix = "../" * relative_path.count("/")
    for name in SCRIPTS:
        script = f'<script defer src="{prefix}{name}"></script>'
        if script not in source:
            source, count = re.subn(r"</head>", script + "\n</head>", source, count=1, flags=re.I)
            if not count:
                raise ValueError(f"{path}: missing </head>")
    page = Page(source, relative_path)
    if not page.seen_main:
        # Standalone pages without the common layout can use their body.
        body = re.search(r"<body\b[^>]*>(.*?)</body\s*>", source, re.I | re.S)
        if not body:
            raise ValueError(f"{path}: missing document body")
        start, end = body.span(1)
        wrapped = source[:start] + "<main>" + source[start:end] + "</main>" + source[end:]
        page = Page(wrapped, relative_path)
        page.edits = [(offset - len("<main>"), edit) for offset, edit in page.edits]
    for position, edit in reversed(page.edits):
        source = source[:position] + edit + source[position:]
    return source, page.entries


def markdown_entries(path):
    """Link to the section lines in the GitHub-hosted Markdown source."""
    relative_path = path.relative_to(DOCS).as_posix()
    url = f"https://github.com/nagotch/spell/blob/main/docs/{relative_path}"
    title = path.stem
    start, heading, lines, fence = 1, "", [], ""
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        marker = re.match(r"^ {0,3}(`{3,}|~{3,})", line)
        if marker:
            run = marker[1]
            if not fence:
                fence = run
            elif run[0] == fence[0] and len(run) >= len(fence):
                fence = ""
        match = re.match(r"^#{1,6}\s+(.+)", line) if not fence else None
        if match:
            if compact(" ".join(lines)):
                yield [f"{url}#L{start}", title, heading, compact(" ".join(lines))]
            start, heading, lines = number, match[1].replace("`", ""), []
            if line.startswith("# "):
                title = heading
        else:
            lines.append(line)
    if lines:
        yield [f"{url}#L{start}", title, heading, compact(" ".join(lines))]


def build(check=False):
    stale = []
    entries = []

    def update(path, content):
        if path.exists() and path.read_text(encoding="utf-8") == content:
            return
        if check:
            stale.append(path.relative_to(DOCS))
        else:
            path.write_text(content, encoding="utf-8")

    aliases = {f'lib/{page["slug"]}.html': page.get("keywords", []) for page in PAGES}
    for path in sorted(DOCS.rglob("*.html")):
        source, records = read_page(path, path.read_text(encoding="utf-8"))
        update(path, source)
        keywords = aliases.get(path.relative_to(DOCS).as_posix())
        if keywords and records:
            records[0].append(" ".join(keywords))
        entries.extend(records)
    for path in sorted(DOCS.rglob("*.md")):
        if path != DOCS / "language-design.md":
            entries.extend(markdown_entries(path))
    index = ",\n".join(json.dumps(entry, ensure_ascii=False, separators=(",", ":"))
                      for entry in entries)
    update(DOCS / "search-index.json", "[\n" + index + "\n]\n")
    if stale:
        print("検索インデックスを更新してください: python3 tools/gen_docs_search.py")
        for path in stale:
            print(f"  docs/{path}")
    return bool(stale)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true")
    raise SystemExit(build(parser.parse_args().check))
