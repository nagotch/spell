(() => {
  const root = new URL(".", document.currentScript.src);
  const button = document.createElement("button");
  button.type = "button";
  button.className = "docs-search-button";
  button.textContent = "ドキュメント検索";
  button.setAttribute("aria-haspopup", "dialog");
  button.setAttribute("aria-keyshortcuts", "/ Control+K");
  button.title = "/ または Ctrl+K";
  const nav = document.querySelector(".mast nav");
  if (nav) nav.append(button);
  else document.body.prepend(button);

  const dialog = document.createElement("dialog");
  dialog.className = "docs-search";
  dialog.setAttribute("aria-labelledby", "docs-search-title");
  dialog.innerHTML = `
    <div class="docs-search-header">
      <h2 id="docs-search-title"><label for="docs-search-input">ドキュメント検索</label></h2>
      <form method="dialog"><button type="submit">閉じる</button></form>
    </div>
    <input id="docs-search-input" type="search" placeholder="キーワードを入力" autofocus
      role="combobox" aria-controls="docs-search-results" aria-expanded="true" aria-autocomplete="list">
    <p class="docs-search-keys">↑↓ で選択、Enter で移動、Esc で閉じる</p>
    <p class="docs-search-status" role="status"></p>
    <ul class="docs-search-results" id="docs-search-results" role="listbox" aria-label="検索結果"></ul>
  `;
  document.body.append(dialog);

  const input = dialog.querySelector("input");
  const status = dialog.querySelector("[role=status]");
  const results = dialog.querySelector("ul");
  const normalize = (text) => text.normalize("NFKC").toLowerCase();
  const limit = 30;
  let index;
  let pending;
  let active = -1;

  function loadIndex() {
    if (pending || index) return;
    status.textContent = "検索データを読み込み中…";
    pending = fetch(new URL("search-index.json", root))
      .then((response) => {
        if (!response.ok) throw new Error(response.status);
        return response.json();
      })
      .then((entries) => {
        index = entries.map(([url, title, heading, body, aliases = ""]) => ({
          url, title, heading, body,
          fields: [heading, title, aliases, body].map(normalize),
        }));
        render();
      })
      .catch(() => {
        status.textContent = "検索データを読み込めませんでした。検索を開き直すと再試行できます。";
      })
      .finally(() => { pending = undefined; });
  }

  function score(entry, tokens, query) {
    let total = 0;
    for (const token of tokens) {
      const field = entry.fields.findIndex((text) => text.includes(token));
      if (field < 0) return 0;
      total += [8, 5, 3, 1][field];
    }
    const [heading, title] = entry.fields;
    if (heading === query || title.split(" — ")[0] === query) total += 12;
    return total;
  }

  // 同じ点なら、リファレンス・言語ツアー・実行と提出を先に、構文の定義（文法書）を後に出す
  function tieRank(entry) {
    if (/^(cli|guide|reference)\.html/.test(entry.url)) return 0;
    return entry.url.startsWith("grammar.html") ? 2 : 1;
  }

  function snippet(body, tokens) {
    // Locate the match in the original text, even if normalization changes length.
    const words = body.match(/\S+\s*/gu) ?? [];
    let offset = 0;
    for (const word of words) {
      if (tokens.some((token) => normalize(word).includes(token))) break;
      offset += word.length;
    }
    if (offset === body.length) offset = 0;
    const start = Math.max(0, offset - 32);
    const end = Math.min(body.length, start + 145);
    return (start ? "…" : "") + body.slice(start, end).trim() + (end < body.length ? "…" : "");
  }

  // ページの種類。ライブラリは URL で、ほかは title の「 — 」より前で決める
  function kindOf(entry) {
    if (entry.url.startsWith("lib/")) return "ライブラリ";
    if (/^index\.html(#|$)/.test(entry.url)) return "概要";
    return entry.title.split(" — ")[0];
  }

  function select(next) {
    const items = results.children;
    items[active]?.classList.remove("active");
    items[active]?.setAttribute("aria-selected", "false");
    active = items.length ? (next + items.length) % items.length : -1;
    if (active < 0) {
      input.removeAttribute("aria-activedescendant");
      return;
    }
    items[active].classList.add("active");
    items[active].setAttribute("aria-selected", "true");
    input.setAttribute("aria-activedescendant", items[active].id);
    items[active].scrollIntoView({ block: "nearest" });
  }

  function render() {
    if (!index) return;
    active = -1;
    input.removeAttribute("aria-activedescendant");
    results.replaceChildren();
    const query = normalize(input.value).trim();
    if (!query) {
      status.textContent = "";
      return;
    }
    const tokens = [...new Set(query.split(/\s+/u))];
    const matches = index
      .map((entry) => ({ entry, score: score(entry, tokens, query) }))
      .filter((match) => match.score > 0)
      .sort((a, b) => b.score - a.score || tieRank(a.entry) - tieRank(b.entry));

    status.textContent = matches.length
      ? `${matches.length} 件${matches.length > limit ? `（上位 ${limit} 件を表示）` : ""}`
      : "見つかりませんでした";
    for (const [number, { entry }] of matches.slice(0, limit).entries()) {
      const item = document.createElement("li");
      const link = document.createElement("a");
      const badge = document.createElement("em");
      const title = document.createElement("strong");
      const detail = document.createElement("span");
      const excerpt = document.createElement("span");
      item.id = `docs-search-option-${number}`;
      item.setAttribute("role", "option");
      item.setAttribute("aria-selected", "false");
      link.href = new URL(entry.url, root);
      badge.className = "docs-search-kind";
      badge.textContent = kindOf(entry);
      title.textContent = entry.heading || entry.title;
      const page = entry.title.split(" — ")[0];
      if (page !== badge.textContent && page !== title.textContent) detail.textContent = page;
      excerpt.textContent = snippet(entry.body, tokens);
      link.append(badge, title, detail, excerpt);
      item.append(link);
      results.append(item);
    }
    select(0);
  }

  function open() {
    if (dialog.open) return;
    dialog.showModal();
    input.select();
    loadIndex();
  }

  button.addEventListener("click", open);
  document.addEventListener("keydown", (event) => {
    if (dialog.open || event.isComposing || event.defaultPrevented || event.altKey) return;
    const command = event.ctrlKey || event.metaKey;
    const typing = event.target.closest?.("input, textarea, select, [contenteditable]");
    if ((command && !event.shiftKey && event.key.toLowerCase() === "k") ||
        (!command && !typing && event.key === "/")) {
      event.preventDefault();
      open();
    }
  });
  input.addEventListener("input", (event) => {
    if (!event.isComposing) render();
  });
  input.addEventListener("compositionend", render);
  input.addEventListener("keydown", (event) => {
    // 変換中のキーは IME のもの
    if (event.isComposing) return;
    if (event.key === "Escape") {
      event.preventDefault();
      dialog.close();
    } else if (event.key === "ArrowDown" || event.key === "ArrowUp") {
      event.preventDefault();
      select(active + (event.key === "ArrowDown" ? 1 : -1));
    } else if (event.key === "Enter") {
      event.preventDefault();
      const link = results.children[active]?.querySelector("a");
      if (!link) return;
      if (event.ctrlKey || event.metaKey) window.open(link.href, "_blank", "noopener");
      else link.click();
    }
  });
  // Tab で結果に移ったときは、選択も合わせる
  results.addEventListener("focusin", (event) => {
    const item = event.target.closest("li");
    if (item) select([...results.children].indexOf(item));
  });
  results.addEventListener("click", (event) => {
    if (event.target.closest("a") && !event.ctrlKey && !event.metaKey && !event.shiftKey && !event.altKey) {
      dialog.close();
    }
  });
})();
