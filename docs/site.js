/* ドキュメント共通のスクリプト。コードの色分けとコピー、細則の展開、見出しのリンク、
   目次（節の展開・現在位置・絞り込み）を受け持つ。検索は search.js。
   どれも後付けなので、動かなくても本文・章の目次・リンクはそのまま使える。 */
(() => {
  const main = document.querySelector("main");
  if (!main) return;

  const normalize = (text) => text.normalize("NFKC").toLowerCase();

  function element(tag, className, text) {
    const node = document.createElement(tag);
    if (className) node.className = className;
    if (text) node.textContent = text;
    return node;
  }

  function byHash(hash) {
    if (hash.length < 2) return null;
    try {
      return document.getElementById(decodeURIComponent(hash.slice(1)));
    } catch {
      return null;
    }
  }

  /* ---------- 色分け ---------- */

  const words = (text) => new Set(text.split(" "));
  const keywords = words("return if else elif while for break continue def class in in_str " +
    "in_line yn fn and or not assert");
  const constants = words("true false INF INT_MAX INT_MIN");
  const types = words("int bool str float inf char void i32 u8 frac mint99 mint17 DSU");

  // 予約語ではなく、決まった位置でだけ意味を持つ語。[行頭からの文字列, 行の残り] で判定する
  const lineStart = (before) => before.trim() === "";
  const contextual = new Map([
    ["match", (before, after) => lineStart(before) && /^[ \t]+[\w"'(-]/.test(after)],
    ["case", (before, after) => lineStart(before) && /^[ \t]+[\w."'(-]/.test(after)],
    ["enum", (before, after) => lineStart(before) && /^[ \t]+[A-Za-z_]/.test(after)],
    ["type", (before, after) => lineStart(before) && /^[ \t]+\w+(<[^>]*>)?[ \t]*=[^=]/.test(after)],
    ["import", (before) => lineStart(before)],
    ["from", (before, after) => lineStart(before) && /^[ \t]+[\w."']/.test(after)],
    ["as", (before) => /^\s*(from|import)\b/.test(before)],
    ["pass", (before, after) => lineStart(before) && after.trim() === ""],
    ["TESTCASE", (before, after) => lineStart(before) && after.trim() === ""],
    ["rw", (before, after) => /^[ \t]+[A-Za-z_]/.test(after)],
    ["ro", (before, after) => /^[ \t]+[A-Za-z_]/.test(after)],
    ["value", (before, after) => /^[ \t]+class\b/.test(after)],
  ]);

  // start の引用符（または f）から始まる文字列の終わりを返す。f-string の {} の中は式なので、
  // 外側と同じ引用符の文字列があっても、そこでは終わらない
  function stringEnd(code, start) {
    const formatted = code[start] === "f";
    let at = formatted ? start + 1 : start;
    const quote = code[at];
    if (code.startsWith(quote.repeat(3), at)) {
      const close = code.indexOf(quote.repeat(3), at + 3);
      return close < 0 ? code.length : close + 3;
    }
    let depth = 0;
    for (at += 1; at < code.length && code[at] !== "\n";) {
      const c = code[at];
      if (c === "\\" || (formatted && !depth && c === "{" && code[at + 1] === "{")) {
        at += 2;
        continue;
      }
      if (depth && (c === '"' || c === "'")) {
        at = stringEnd(code, at);
        continue;
      }
      if (formatted && c === "{") depth += 1;
      else if (depth && c === "}") depth -= 1;
      else if (!depth && c === quote) return at + 1;
      at += 1;
    }
    return Math.min(at, code.length);
  }

  function attributeEnd(code, start) {
    let depth = 0;
    for (let at = start + 1; at < code.length;) {
      const c = code[at];
      if (c === '"' || c === "'") {
        at = stringEnd(code, at);
        continue;
      }
      if (c === "[") depth += 1;
      else if (c === "]" && --depth === 0) return at + 1;
      at += 1;
    }
    return code.length;
  }

  function wordClass(code, word, start, generics) {
    if (code[start - 1] === "." && code[start - 2] !== ".") return "";
    if (keywords.has(word)) return "hl-keyword";
    const rule = contextual.get(word);
    if (rule) {
      const lineEnd = code.indexOf("\n", start);
      const before = code.slice(code.lastIndexOf("\n", start) + 1, start);
      const after = code.slice(start + word.length, lineEnd < 0 ? code.length : lineEnd);
      return rule(before, after) ? "hl-keyword" : "";
    }
    if (generics.has(word) || types.has(word)) return "hl-type";
    if (constants.has(word) || word === "T" || word === "F") return "hl-number";
    return /^[A-Z]\w*[a-z]/.test(word) ? "hl-type" : "";
  }

  function highlight(pre) {
    const code = pre.textContent;
    // `class Box<T>` のように宣言された1文字の型引数は、T / F でも型として扱う
    const generics = new Set();
    for (const [, list] of code.matchAll(/(?:class|def|type)[ \t]+\w+[ \t]*<([^>\n]*)>/g)) {
      for (const name of list.match(/\b[A-Z]\b/g) ?? []) generics.add(name);
    }
    const out = document.createDocumentFragment();
    const identifier = /[A-Za-z_]\w*/y;
    const number = /0[xX][\da-fA-F_]+|0[bB][01_]+|\d[\d_]*(?:\.\d[\d_]*)?(?:[eE]-?\d[\d_]*)?/y;
    let plain = 0;
    for (let at = 0; at < code.length;) {
      const c = code[at];
      let end = at + 1;
      let kind = "";
      if (c === "#" && code[at + 1] === "[") {
        end = attributeEnd(code, at);
        kind = "hl-attribute";
      } else if (c === "#") {
        end = code.indexOf("\n", at);
        if (end < 0) end = code.length;
        kind = "hl-comment";
      } else if (c === "/" && code[at + 1] === "*") {
        const close = code.indexOf("*/", at + 2);
        end = close < 0 ? code.length : close + 2;
        kind = "hl-comment";
      } else if (c === '"' || c === "'" || (c === "f" && /["']/.test(code[at + 1] ?? ""))) {
        end = stringEnd(code, at);
        kind = "hl-string";
      } else if (/[A-Za-z_]/.test(c)) {
        identifier.lastIndex = at;
        const word = identifier.exec(code)[0];
        end = at + word.length;
        kind = wordClass(code, word, at, generics);
      } else if (/\d/.test(c)) {
        number.lastIndex = at;
        end = at + number.exec(code)[0].length;
        kind = "hl-number";
      }
      if (kind) {
        out.append(code.slice(plain, at), element("span", kind, code.slice(at, end)));
        plain = end;
      }
      at = end;
    }
    out.append(code.slice(plain));
    pre.replaceChildren(out);
  }

  // 設定ファイルの例は spell ではないので、見出しの拡張子で除く
  for (const figure of main.querySelectorAll("figure.code")) {
    const caption = figure.querySelector("figcaption")?.textContent ?? "";
    const pre = figure.querySelector("pre");
    if (pre && !pre.firstElementChild && !/\.(lua|toml|json|vim|sh|ebnf)\b/i.test(caption)) {
      highlight(pre);
    }
  }

  /* ---------- コピー ---------- */

  async function copyText(text) {
    try {
      await navigator.clipboard.writeText(text);
      return true;
    } catch {
      // clipboard が使えない環境（http で開いたときなど）
      const area = element("textarea");
      area.value = text;
      document.body.append(area);
      area.select();
      const copied = document.execCommand("copy");
      area.remove();
      return copied;
    }
  }

  function copyButton(pre) {
    const button = element("button", "copy-button", "コピー");
    button.type = "button";
    button.setAttribute("aria-live", "polite");
    let timer;
    button.addEventListener("click", async () => {
      button.textContent = await copyText(pre.textContent) ? "コピーしました" : "コピーできません";
      clearTimeout(timer);
      timer = setTimeout(() => { button.textContent = "コピー"; }, 1500);
    });
    return button;
  }

  for (const figure of main.querySelectorAll("figure.code, figure.out")) {
    const pre = figure.querySelector("pre");
    const caption = figure.querySelector("figcaption");
    if (pre && caption) caption.append(copyButton(pre));
  }
  for (const pre of main.querySelectorAll("pre.plain:not(.gr)")) {
    const box = element("div", "copy-box");
    pre.before(box);
    box.append(pre, copyButton(pre));
  }

  /* ---------- 細則（折りたたみ） ---------- */

  // 行き先が閉じた細則の中にあれば開く。開いたときは true
  function reveal(target) {
    let opened = false;
    for (let box = target?.closest("details"); box; box = box.parentElement.closest("details")) {
      if (!box.open) {
        box.open = true;
        opened = true;
      }
    }
    return opened;
  }

  // 同じページ内のリンクは、移動の前に開く（同じハッシュを選び直すと hashchange が来ない）
  document.addEventListener("click", (event) => {
    const link = event.target.closest?.("a[href]");
    if (!link) return;
    const url = new URL(link.href, location.href);
    if (url.origin === location.origin && url.pathname === location.pathname) {
      reveal(byHash(url.hash));
    }
  }, true);

  addEventListener("hashchange", () => {
    const target = byHash(location.hash);
    if (reveal(target)) target.scrollIntoView();
  });

  const fine = [...main.querySelectorAll("details.detail-box, details.row-detail")];
  if (fine.length) {
    const button = element("button", "fine-toggle", "細則をすべて開く");
    button.type = "button";
    const update = () => {
      button.textContent = fine.every((box) => box.open) ? "細則をすべて閉じる" : "細則をすべて開く";
    };
    button.addEventListener("click", () => {
      const open = !fine.every((box) => box.open);
      for (const box of fine) box.open = open;
      update();
    });
    for (const box of fine) box.addEventListener("toggle", update);
    const lede = main.querySelector(".lede") ?? main.querySelector("h1");
    if (lede) lede.after(button);
    else main.prepend(button);
  }

  /* ---------- 見出しのリンク ---------- */

  for (const heading of main.querySelectorAll("h2[id], h3[id], h4[id]")) {
    const link = element("a", "anchor");
    link.href = `#${encodeURIComponent(heading.id)}`;
    link.setAttribute("aria-label", "この見出しへのリンク");
    heading.append(link);
  }

  /* ---------- 目次 ---------- */

  const side = document.querySelector(".side");
  if (side) buildSidebar(side);

  // 上の変更で行き先がずれるので、ハッシュつきで開いたときは移動し直す
  const target = byHash(location.hash);
  const navigation = performance.getEntriesByType("navigation")[0]?.type;
  if (reveal(target) || (target && navigation === "navigate")) {
    target.scrollIntoView({ behavior: "instant" });
  }

  function buildSidebar(side) {
    const wide = matchMedia("(min-width: 1024px)");
    const listAfter = (label) => [...side.querySelectorAll(".side-h")]
      .find((head) => head.textContent === label)?.nextElementSibling;
    const documents = listAfter("ドキュメント");
    const pageList = listAfter("このページ");
    const lists = [...side.querySelectorAll(".side-list")].filter((list) => list !== documents);
    const links = new Map(); // 見出しの id → 目次のリンク

    function label(heading) {
      const copy = heading.cloneNode(true);
      for (const extra of copy.querySelectorAll(".no, .anchor")) extra.remove();
      return copy.textContent.trim();
    }

    function item(heading) {
      const li = element("li");
      const link = element("a", "", label(heading));
      link.href = `#${encodeURIComponent(heading.id)}`;
      li.append(link);
      return li;
    }

    function subList(li) {
      let list = li.querySelector(":scope > ul");
      if (!list) {
        list = element("ul", "side-sub");
        li.append(list);
      }
      return list;
    }

    // 章の下に節を入れる。文法書のように節が最初から並んでいれば、その項目を移す
    const headings = [...main.querySelectorAll("h2[id], h3[id]")];
    if (pageList) {
      const existing = new Map();
      for (const link of pageList.querySelectorAll('a[href^="#"]')) {
        const heading = byHash(link.getAttribute("href"));
        if (heading) existing.set(heading, link.parentElement);
      }
      let chapter = null;
      for (const heading of headings) {
        const li = existing.get(heading) ?? item(heading);
        if (heading.tagName === "H2") {
          if (!existing.has(heading)) {
            if (chapter) chapter.after(li);
            else pageList.prepend(li);
          }
          chapter = li;
        } else if (chapter) {
          subList(chapter).append(li);
        } else if (!existing.has(heading)) {
          pageList.append(li);
        }
        links.set(heading.id, li.firstElementChild);
      }
    }

    // lib/ の目次は項目の一覧なので、今のページの見出しはその項目の下に入れる
    const here = lists.map((list) => list.querySelector("a.here")).find(Boolean);
    if (!pageList && here && headings.length) {
      here.parentElement.classList.add("open");
      for (const heading of headings) {
        const li = item(heading);
        if (heading.tagName === "H3") li.className = "deep";
        subList(here.parentElement).append(li);
        links.set(heading.id, li.firstElementChild);
      }
    }

    /* 現在位置 */

    const tracked = headings.filter((heading) => links.has(heading.id));
    let current = null;

    // 目次の枠だけを送り、ページは動かさない
    function show(link, always) {
      if (!link || link.closest("details:not([open])") || side.scrollHeight <= side.clientHeight) return;
      const box = side.getBoundingClientRect();
      const row = link.getBoundingClientRect();
      if (always || row.top < box.top + 48 || row.bottom > box.bottom - 24) {
        side.scrollTop += row.top - box.top - side.clientHeight / 3;
      }
    }

    function chapterOf(link) {
      let li = link.parentElement;
      if (li.parentElement.classList.contains("side-sub")) li = li.parentElement.parentElement;
      return li;
    }

    function spy() {
      let found = null;
      for (const heading of tracked) {
        if (heading.getBoundingClientRect().top > 96) break;
        found = heading;
      }
      // ページの末尾の節は上端まで来ないので、下まで送ったら別に決める
      if (innerHeight + scrollY >= document.documentElement.scrollHeight - 2) {
        const chosen = byHash(location.hash);
        const last = tracked.at(-1);
        if (chosen && links.has(chosen.id) && chosen.getBoundingClientRect().top >= 0) found = chosen;
        else if (last && last.getBoundingClientRect().top < innerHeight) found = last;
      }
      if (found === current) return;
      if (current) {
        const old = links.get(current.id);
        old.classList.remove("now");
        old.removeAttribute("aria-current");
        if (pageList) chapterOf(old).classList.remove("open");
      }
      current = found;
      showPlace();
      if (!current) return;
      const link = links.get(current.id);
      link.classList.add("now");
      link.setAttribute("aria-current", "location");
      if (pageList) chapterOf(link).classList.add("open");
      if (!side.classList.contains("filtering")) show(link);
    }

    let queued = false;
    const schedule = () => {
      if (queued) return;
      queued = true;
      requestAnimationFrame(() => {
        queued = false;
        spy();
      });
    };
    addEventListener("scroll", schedule, { passive: true });
    addEventListener("resize", schedule);

    /* lib/ の狭い画面では「目次」の行が上端に残るので、そこに現在地を出す */

    let toggle = null;
    const sticky = side.parentElement.classList.contains("lib-layout");
    function showPlace() {
      if (!toggle || !sticky) return;
      const link = current ? links.get(current.id) : here;
      toggle.textContent = link ? `目次 — ${link.textContent}` : "目次";
    }

    /* 絞り込み */

    const count = lists.reduce((sum, list) => sum + list.querySelectorAll("a").length, 0);
    if (count >= 8) {
      const input = element("input", "side-filter");
      input.type = "search";
      input.placeholder = "目次を絞り込む";
      input.setAttribute("aria-label", "目次を絞り込む");
      const empty = element("p", "side-empty", "該当する項目はありません");
      empty.hidden = true;
      side.prepend(input, empty);

      const groups = lists.map((list) => list.closest(".side-group")).filter(Boolean);
      let opened = null; // 絞り込む前のグループの開閉

      const filter = () => {
        const query = normalize(input.value).trim();
        if (query) opened ??= groups.map((group) => group.open);
        const match = (li) => normalize(li.firstElementChild.textContent).includes(query);
        side.classList.toggle("filtering", query !== "");
        let any = false;
        for (const list of lists) {
          let visible = false;
          for (const li of list.children) {
            const own = match(li);
            let child = false;
            for (const sub of li.querySelectorAll(":scope > ul > li")) {
              sub.hidden = !own && !match(sub);
              child ||= !sub.hidden;
            }
            li.hidden = !own && !child;
            visible ||= !li.hidden;
          }
          list.hidden = !visible;
          if (list.previousElementSibling?.classList.contains("side-h")) {
            list.previousElementSibling.hidden = !visible;
          }
          any ||= visible;
        }
        empty.hidden = any;
        // 絞り込み中は該当するグループを開き、終わったら元の開閉に戻す
        groups.forEach((group, at) => {
          const visible = !group.querySelector(".side-list").hidden;
          group.hidden = !visible;
          if (query) group.open = visible;
          else if (opened) group.open = opened[at];
        });
        if (!query) opened = null;
        if (query) side.scrollTop = 0;
        else show(side.querySelector("a.now") ?? here);
      };
      input.addEventListener("input", filter);
      input.addEventListener("keydown", (event) => {
        if (event.isComposing) return;
        if (event.key === "Escape") {
          input.value = "";
          filter();
        } else if (event.key === "Enter" && input.value.trim()) {
          const query = normalize(input.value).trim();
          const first = lists.flatMap((list) => [...list.querySelectorAll("a")])
            .find((link) => normalize(link.textContent).includes(query));
          first?.click();
        }
      });
    }

    /* 狭い画面では「目次」の1行にたたむ */

    toggle = element("button", "side-toggle", "目次");
    toggle.type = "button";
    toggle.setAttribute("aria-expanded", "false");
    side.prepend(toggle);
    side.classList.add("js");
    const setOpen = (open) => {
      side.classList.toggle("open", open);
      toggle.setAttribute("aria-expanded", String(open));
      if (open) show(side.querySelector("a.now") ?? here, true);
    };
    toggle.addEventListener("click", () => setOpen(!side.classList.contains("open")));
    // 移動先の位置が決まる前にたたむ
    side.addEventListener("click", (event) => {
      if (!wide.matches && event.target.closest("a")) setOpen(false);
    });

    spy();
    showPlace();
    if (!current) show(here, true);
  }
})();
