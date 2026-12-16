(() => {
  const root = new URL(".", document.currentScript.src);
  const button = document.createElement("button");
  button.type = "button";
  button.className = "docs-search-button";
  button.textContent = "ドキュメント検索";
  button.setAttribute("aria-haspopup", "dialog");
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
    <input id="docs-search-input" type="search" placeholder="キーワードを入力" autofocus>
    <p class="docs-search-status" role="status"></p>
    <ul class="docs-search-results"></ul>
  `;
  document.body.append(dialog);

  const input = dialog.querySelector("input");
  const status = dialog.querySelector("[role=status]");
  const results = dialog.querySelector("ul");
  const normalize = (text) => text.normalize("NFKC").toLowerCase();
  const limit = 30;
  let index;
  let pending;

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

  function render() {
    if (!index) return;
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
      .sort((a, b) => b.score - a.score);

    status.textContent = matches.length
      ? `${matches.length} 件${matches.length > limit ? `（上位 ${limit} 件を表示）` : ""}`
      : "見つかりませんでした";
    for (const { entry } of matches.slice(0, limit)) {
      const item = document.createElement("li");
      const link = document.createElement("a");
      const title = document.createElement("strong");
      const detail = document.createElement("span");
      const excerpt = document.createElement("span");
      link.href = new URL(entry.url, root);
      title.textContent = entry.heading || entry.title;
      if (entry.heading) detail.textContent = entry.title;
      excerpt.textContent = snippet(entry.body, tokens);
      link.append(title, detail, excerpt);
      item.append(link);
      results.append(item);
    }
  }

  button.addEventListener("click", () => {
    dialog.showModal();
    loadIndex();
  });
  input.addEventListener("input", (event) => {
    if (!event.isComposing) render();
  });
  input.addEventListener("compositionend", render);
  input.addEventListener("keydown", (event) => {
    if (event.key === "Escape" && !event.isComposing) {
      event.preventDefault();
      dialog.close();
    }
  });
  results.addEventListener("click", (event) => {
    if (event.target.closest("a") && !event.ctrlKey && !event.metaKey && !event.shiftKey && !event.altKey) {
      dialog.close();
    }
  });
})();
