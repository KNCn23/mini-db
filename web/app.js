// Draws what mini-db (compiled to WebAssembly) reports about its pages.

const TEXT = {
  en: {
    title: "Watch a database grow its tree",
    intro: "This is mini-db, a SQL database written from scratch in C. It runs in your browser and keeps every table in a B+tree. Insert rows and watch its pages fill, split and merge.",
    source: "Source on GitHub", otherLang: "Türkçe",
    tree: "B+tree", tables: "Tables", actions: "Change the table", examples: "Examples",
    legendRead: "read", legendChanged: "changed", legendAdded: "new page",
    append: "Insert 10 in order", scatter: "Insert 10 at random", remove: "Delete a range", find: "Find a row", restart: "Start over",
    sqlTitle: "Write SQL", run: "Run", runHint: "Ctrl + Enter",
    diskTitle: "Cut the power",
    diskIntro: "Every change is saved to a log first. The database file catches up later, so parts of it can be lost at any moment. Cut the power and see what the log is for.",
    logFile: "Log", dbFile: "Database file", cut: "Cut the power",
    footer: "Pages are 256 bytes here so that you can see them split; the real database uses 4096. A row is drawn as tall as the bytes it takes up. Nothing leaves your browser.",
    empty: "No tables yet. Run a CREATE TABLE statement, or start over.",
    tooLarge: (n) => `This tree has ${n} pages, too many to draw. Delete some rows or start over.`,
    facts: (s, n) => `${s.rows} ${s.rows === 1 ? "row" : "rows"}, ${n} ${n === 1 ? "page" : "pages"}, ${s.depth} ${s.depth === 1 ? "level" : "levels"}${s.free ? `, ${s.free} free` : ""}`,
    did: (r) => `Read ${r.read} ${r.read === 1 ? "page" : "pages"}, changed ${r.changed}, added ${r.added}, freed ${r.freed}.`,
    ready: "Press a button below, or write your own SQL.",
    openTxn: "Transaction open: nothing is saved until COMMIT.",
    logCount: (n) => `${n} saved ${n === 1 ? "page" : "pages"}`,
    fileCount: (n, w) => w ? `${w} of ${n} pages not safe yet` : `all ${n} pages safe`,
    more: (n) => `${n} more rows not shown`, noRows: "No rows.",
    cutDone: (lost, n, txn) => `${lost ? `The database file lost ${lost} ${lost === 1 ? "page" : "pages"}.` : "The database file was already safe."} ${n ? `The log brought back ${n} ${n === 1 ? "transaction" : "transactions"}.` : "The log had nothing to bring back."} ${txn ? "The open transaction is gone, because it was never committed." : "Every committed row is there."}`,
    nothingToFind: "The table is empty. Insert some rows first.",
    loadFailed: "The database could not be loaded. Reload the page to try again.",
  },
  tr: {
    title: "Bir veritabanının ağacını büyütmesini izle",
    intro: "Bu, C ile sıfırdan yazılmış bir SQL veritabanı olan mini-db. Tarayıcında çalışır ve her tabloyu bir B+tree içinde tutar. Satır ekle; sayfaların dolmasını, bölünmesini ve birleşmesini izle.",
    source: "GitHub'da kaynak kodu", otherLang: "English",
    tree: "B+tree", tables: "Tablolar", actions: "Tabloyu değiştir", examples: "Örnekler",
    legendRead: "okundu", legendChanged: "değişti", legendAdded: "yeni sayfa",
    append: "Sırayla 10 satır ekle", scatter: "Rastgele 10 satır ekle", remove: "Bir aralığı sil", find: "Bir satır bul", restart: "Baştan başla",
    sqlTitle: "SQL yaz", run: "Çalıştır", runHint: "Ctrl + Enter",
    diskTitle: "Elektriği kes",
    diskIntro: "Her değişiklik önce günlüğe kaydedilir. Veritabanı dosyası sonradan yetişir, yani bir kısmı her an kaybolabilir. Elektriği kes ve günlüğün ne işe yaradığını gör.",
    logFile: "Günlük", dbFile: "Veritabanı dosyası", cut: "Elektriği kes",
    footer: "Bölünmeleri görebilmen için sayfalar burada 256 bayt; gerçek veritabanı 4096 kullanır. Her satır, kapladığı bayt kadar yüksek çizilir. Hiçbir veri tarayıcından çıkmaz.",
    empty: "Henüz tablo yok. Bir CREATE TABLE komutu çalıştır veya baştan başla.",
    tooLarge: (n) => `Bu ağaçta ${n} sayfa var, çizmek için fazla büyük. Biraz satır sil veya baştan başla.`,
    facts: (s, n) => `${s.rows} satır, ${n} sayfa, ${s.depth} seviye${s.free ? `, ${s.free} boş sayfa` : ""}`,
    did: (r) => `${r.read} sayfa okundu, ${r.changed} değişti, ${r.added} eklendi, ${r.freed} boşaldı.`,
    ready: "Aşağıdaki düğmelerden birine bas veya kendi SQL komutunu yaz.",
    openTxn: "Transaction açık: COMMIT'e kadar hiçbir şey kaydedilmez.",
    logCount: (n) => `${n} kayıtlı sayfa`,
    fileCount: (n, w) => w ? `${n} sayfanın ${w} tanesi henüz güvende değil` : `${n} sayfanın hepsi güvende`,
    more: (n) => `${n} satır daha var`, noRows: "Satır yok.",
    cutDone: (lost, n, txn) => `${lost ? `Veritabanı dosyası ${lost} sayfa kaybetti.` : "Veritabanı dosyası zaten güvendeydi."} ${n ? `Günlük ${n} transaction'ı geri getirdi.` : "Günlükte geri getirilecek bir şey yoktu."} ${txn ? "Açık transaction kayboldu, çünkü COMMIT edilmemişti." : "Kaydedilmiş her satır yerinde."}`,
    nothingToFind: "Tablo boş. Önce birkaç satır ekle.",
    loadFailed: "Veritabanı yüklenemedi. Yeniden denemek için sayfayı yenile.",
  },
};

const EXAMPLES = [
  "SELECT * FROM users WHERE id > 20 AND id <= 40;",
  "EXPLAIN SELECT * FROM users WHERE id > 20 AND id <= 40;",
  "UPDATE users SET age = 30 WHERE name = 'Ada';",
  "BEGIN; DELETE FROM users;",
  "ROLLBACK;",
  "CREATE TABLE notes (id INT PRIMARY KEY, body TEXT);",
];
const NAMES = ["Ada", "Alan", "Grace", "Linus", "Edsger", "Barbara", "Ken", "Dennis", "Radia", "Donald"];
const CREATE = "CREATE TABLE users (id INT PRIMARY KEY, name TEXT, age INT);";

const $ = (id) => document.getElementById(id);
const calm = matchMedia("(prefers-reduced-motion: reduce)");
let lang = (() => {
  try { return localStorage.getItem("lang"); } catch { return null; }
})() ?? (navigator.language.startsWith("tr") ? "tr" : "en");
if (!TEXT[lang]) lang = "en";
const t = (key, ...args) => typeof TEXT[lang][key] === "function" ? TEXT[lang][key](...args) : TEXT[lang][key];

/* ---- the database ---- */

let wasm;

async function load() {
  const ENOSYS = 52;
  const env = new Proxy({}, { get: () => () => ENOSYS }); // no files, clocks or arguments needed
  const bytes = await (await fetch("minidb.wasm")).arrayBuffer();
  const { instance } = await WebAssembly.instantiate(bytes, { wasi_snapshot_preview1: env });
  wasm = instance.exports;
  wasm._initialize?.();
}

function pass(text) {
  const bytes = new TextEncoder().encode(text.replaceAll("\0", "") + "\0");
  const at = wasm.demo_alloc(bytes.length);
  new Uint8Array(wasm.memory.buffer).set(bytes, at);
  return { at, bytes };
}

function take(at) {
  const bytes = new Uint8Array(wasm.memory.buffer);
  return JSON.parse(new TextDecoder().decode(bytes.subarray(at, bytes.indexOf(0, at))));
}

const db = {
  run: (sql) => take(wasm.demo_run(pass(sql).at)),
  state: (table) => take(wasm.demo_state(pass(table).at)),
  split(sql) { // offsets are bytes, not characters
    const list = [];
    for (;;) {
      const { at, bytes } = pass(sql);
      const end = wasm.demo_statement_end(at);
      if (!end) break;
      list.push(new TextDecoder().decode(bytes.subarray(0, end)).trim());
      sql = new TextDecoder().decode(bytes.subarray(end, bytes.length - 1));
    }
    if (sql.trim()) list.push(sql.trim());
    return list;
  },
};

/* ---- drawing the tree ---- */

const LEAF = { w: 54, scale: 0.62, gap: 12 };      // height follows the bytes
const NODE = { h: 34, scale: 1.45, gap: 24 };      // width follows the bytes
const TAB = 13, LEVEL = 92, MAX_DRAWN = 400;
const READ = 1, CHANGED = 2, ADDED = 4;
const SVG = "http://www.w3.org/2000/svg";
let drawn = new Map();

function svg(tag, attrs, text) {
  const el = document.createElementNS(SVG, tag);
  for (const k in attrs) el.setAttribute(k, attrs[k]);
  if (text !== undefined) el.textContent = text;
  return el;
}

const flagClass = (f) => f & ADDED ? "added" : f & CHANGED ? "changed" : f & READ ? "read" : "";
const countPages = (p) => p ? 1 + p.children.reduce((n, c) => n + countPages(c), 0) : 0;

function layout(tree, pageSize) {
  const pages = [];
  const place = (page, x, level) => {
    page.y = level * LEVEL;
    page.w = page.leaf ? LEAF.w : pageSize * NODE.scale;
    page.h = page.leaf ? TAB + pageSize * LEAF.scale : TAB + NODE.h;
    pages.push(page);
    if (page.leaf) { page.x = x; return page.w; }
    const gap = page.children[0].leaf ? LEAF.gap : NODE.gap;
    let width = -gap;
    const below = [];
    for (const child of page.children) {
      const first = pages.length;
      width += gap;
      width += place(child, x + width, level + 1);
      below.push(first);
    }
    const spare = page.w - width;
    if (spare > 0) { // the parent is wider: center the children under it
      for (const p of pages.slice(below[0])) p.x += spare / 2;
      width = page.w;
    }
    page.x = x + (width - page.w) / 2;
    return width;
  };
  const width = place(tree, 0, 0);
  return { pages, width, height: Math.max(...pages.map((p) => p.y + p.h)) };
}

function drawPage(page, pageSize) {
  const g = svg("g");
  g.append(svg("rect", { class: "sheet", width: page.w, height: page.h, rx: 3 }),
    svg("path", { class: "tab", d: `M0 ${TAB}V3a3 3 0 0 1 3-3h${page.w - 6}a3 3 0 0 1 3 3v${TAB - 3}z` }),
    svg("text", { class: "tab-text", x: 5, y: 9.5 }, page.no));
  let at = 0;
  for (const [key, bytes] of page.cells) {
    const size = bytes * (page.leaf ? LEAF.scale : NODE.scale);
    const box = page.leaf ? { x: 2, y: TAB + at + 1, width: page.w - 4, height: size - 1 }
      : { x: at + 2, y: TAB + 2, width: size - 1, height: NODE.h - 4 };
    const cx = box.x + box.width / 2, cy = box.y + box.height / 2;
    const text = svg("text", { class: "cell-text", x: cx, y: cy }, key);
    const room = page.leaf ? 9 : 3;
    if (!page.leaf && key.length > room) text.setAttribute("transform", `rotate(-90 ${cx} ${cy})`);
    const fits = page.leaf ? room : 5;
    if (key.length > fits) {
      text.textContent = key.slice(0, fits - 1) + "…";
      text.append(svg("title", {}, key));
    }
    g.append(svg("rect", { class: "cell", ...box }), text);
    at += size;
  }
  g.append(svg("rect", { class: "mark", x: -1, y: -1, width: page.w + 2, height: page.h + 2, rx: 4 }));
  g.append(svg("title", {}, `#${page.no}: ${pageSize - 12 - page.free} / ${pageSize - 12} B`));
  return g;
}

function draw(state) {
  const stage = $("stage"), tree = $("tree");
  const total = countPages(state.tree);
  stage.querySelector("p")?.remove();
  const drawable = state.tree && total <= MAX_DRAWN;
  tree.style.display = drawable ? "" : "none";
  $("facts").textContent = state.tree ? t("facts", state, total) : "";
  if (!drawable) {
    const p = document.createElement("p");
    p.textContent = state.tree ? t("tooLarge", total) : t("empty");
    stage.append(p);
    tree.replaceChildren();
    drawn = new Map();
    return;
  }

  const { pages, width, height } = layout(state.tree, state.pageSize);
  const pad = 24;
  const scale = Math.min(1.25, Math.max(0.62, Math.min((stage.clientWidth - 4) / (width + 2 * pad), (stage.clientHeight - 4) / (height + 2 * pad))));
  tree.setAttribute("viewBox", `${-pad} ${-pad} ${width + 2 * pad} ${height + 2 * pad}`);
  tree.setAttribute("width", (width + 2 * pad) * scale);
  tree.setAttribute("height", (height + 2 * pad) * scale);

  const links = [];
  for (const page of pages) {
    page.children.forEach((child, i) => {
      // a child hangs below the left edge of the key that bounds it from above
      const keys = page.cells.slice(0, i).reduce((n, c) => n + c[1], 0) * NODE.scale;
      const x = page.x + 2 + keys + (i < page.cells.length ? page.cells[i][1] * NODE.scale / 2 : 8);
      const y = page.y + page.h, cx = child.x + child.w / 2, mid = (y + child.y) / 2;
      links.push(svg("path", { class: `link ${child.flags && page.flags ? "read" : ""}`, d: `M${x} ${y}C${x} ${mid} ${cx} ${mid} ${cx} ${child.y}` }));
    });
  }

  const next = new Map(), groups = [];
  for (const page of pages) {
    const g = drawPage(page, state.pageSize);
    g.setAttribute("class", `page ${flagClass(page.flags)}`);
    const old = drawn.get(page.no);
    const from = old ?? { x: page.x, y: page.y - 16 };
    g.style.transform = `translate(${from.x}px, ${from.y}px)`;
    if (!old && drawn.size) g.style.opacity = 0;
    next.set(page.no, { x: page.x, y: page.y });
    groups.push([g, page]);
  }
  tree.replaceChildren(...links, ...groups.map(([g]) => g));
  tree.getBoundingClientRect(); // makes the browser take the old positions as the start
  for (const [g, page] of groups) {
    g.style.transform = `translate(${page.x}px, ${page.y}px)`;
    g.style.opacity = 1;
  }
  drawn = next;

  const target = pages.find((p) => p.leaf && p.flags & (ADDED | CHANGED)) ?? pages.find((p) => p.leaf && p.flags);
  if (target) stage.scrollTo({ left: (target.x + target.w / 2 + pad) * scale - stage.clientWidth / 2, top: stage.scrollHeight, behavior: calm.matches ? "auto" : "smooth" });
}

/* ---- the rest of the page ---- */

let table = "users", last = null, cutText = null, busy = false;

function strip(el, n, kind) {
  const shown = Math.min(n, 400);
  el.replaceChildren(...Array.from({ length: shown }, (_, i) => {
    const box = document.createElement("i");
    if (kind[i] === "w") box.className = "w";
    return box;
  }));
}

function show() {
  let state = db.state(table);
  if (!state.tables.includes(table) && state.tables.length) {
    table = state.tables[0];
    state = db.state(table);
  }
  draw(state);
  $("tables").replaceChildren(...state.tables.map((name) => {
    const b = document.createElement("button");
    b.type = "button";
    b.textContent = name;
    b.setAttribute("aria-pressed", name === table);
    b.onclick = () => { table = name; drawn = new Map(); show(); };
    return b;
  }));
  $("what").textContent = [last?.error || (last ? t("did", last) : t("ready")), state.inTransaction ? t("openTxn") : ""].join(" ");
  const waiting = [...state.file].filter((c) => c === "w").length;
  $("log-count").textContent = t("logCount", state.log);
  $("file-count").textContent = t("fileCount", state.file.length, waiting);
  strip($("log-strip"), state.log, "");
  strip($("file-strip"), state.file.length, state.file);
  $("cut-result").textContent = cutText ? t("cutDone", ...cutText) : "";
  return { state, waiting };
}

function record(sql, result) {
  const li = document.createElement("li");
  const line = (cls, text) => {
    const div = document.createElement("div");
    div.className = cls;
    div.textContent = text;
    li.append(div);
  };
  line("", sql);
  if (result.error) line("error", result.error);
  else if (result.columns.length && !result.rows.length) line("note", t("noRows"));
  else if (result.columns.length) {
    const box = document.createElement("div"), grid = document.createElement("table");
    box.className = "scroll";
    const row = (cells, tag) => {
      const tr = grid.insertRow();
      for (const c of cells) {
        const cell = document.createElement(tag);
        cell.textContent = c;
        tr.append(cell);
      }
    };
    row(result.columns, "th");
    result.rows.forEach((r) => row(r, "td"));
    box.append(grid);
    li.append(box);
    if (result.count > result.rows.length) line("note", t("more", result.count - result.rows.length));
  }
  $("log").prepend(li);
  while ($("log").children.length > 60) $("log").lastChild.remove();
}

/* Runs statements one after another, slowly enough to follow. */
async function play(list, { quiet = false } = {}) {
  if (busy) return;
  busy = true;
  cutText = null;
  document.querySelectorAll("#actions button, #cut, form .primary").forEach((b) => b.disabled = true);
  try {
    for (const [i, sql] of list.entries()) {
      last = db.run(sql);
      if (last.table && !last.error) table = last.table;
      if (!quiet) {
        record(sql, last);
        show();
        if (i < list.length - 1 && !calm.matches) await new Promise((ok) => setTimeout(ok, list.length > 30 ? 60 : 260));
      }
      if (last.error) break;
    }
  } finally {
    busy = false;
    document.querySelectorAll("#actions button, #cut, form .primary").forEach((b) => b.disabled = false);
  }
  if (quiet) { last = null; show(); }
}

const row = (id) => `(${id}, '${NAMES[Math.floor(Math.random() * NAMES.length)]}', ${18 + Math.floor(Math.random() * 60)})`;
const insert = (id) => `INSERT INTO users VALUES ${row(id)};`;
const random = (n) => Math.floor(Math.random() * n);

/* The buttons work on the users table and bring it back if it is missing. */
function userIds() {
  const setup = db.state("users").tables.includes("users") ? [] : [CREATE];
  const ids = setup.length ? [] : collect(db.state("users").tree);
  return { setup, ids };
}

function collect(page, ids = []) {
  if (page.leaf) for (const [key] of page.cells) ids.push(Number(key));
  else page.children.forEach((c) => collect(c, ids));
  return ids;
}

const ACTIONS = {
  append() {
    const { setup, ids } = userIds();
    const top = ids.at(-1) ?? 0;
    return [...setup, ...Array.from({ length: 10 }, (_, i) => insert(top + 1 + i))];
  },
  scatter() {
    const { setup, ids } = userIds();
    const taken = new Set(ids), limit = Math.max(999, taken.size * 3), list = [];
    while (list.length < 10) {
      const id = 1 + random(limit);
      if (taken.has(id)) continue;
      taken.add(id);
      list.push(insert(id));
    }
    return [...setup, ...list];
  },
  remove() {
    const { ids } = userIds();
    if (!ids.length) return null;
    const n = Math.min(ids.length, Math.max(8, Math.ceil(ids.length / 5)));
    const from = random(ids.length - n + 1);
    return [`DELETE FROM users WHERE id >= ${ids[from]} AND id <= ${ids[from + n - 1]};`];
  },
  find() {
    const { ids } = userIds();
    return ids.length ? [`SELECT * FROM users WHERE id = ${ids[random(ids.length)]};`] : null;
  },
};

async function start() {
  wasm.demo_start();
  table = "users";
  drawn = new Map();
  $("log").replaceChildren();
  await play([CREATE, ...Array.from({ length: 34 }, (_, i) => insert((i + 1) * 3))], { quiet: true });
}

function translate() {
  document.documentElement.lang = lang;
  document.querySelectorAll("[data-t]").forEach((el) => el.textContent = t(el.dataset.t));
  document.querySelectorAll("[data-t-label]").forEach((el) => el.setAttribute("aria-label", t(el.dataset.tLabel)));
  $("lang").textContent = t("otherLang");
}

$("lang").onclick = () => {
  lang = lang === "en" ? "tr" : "en";
  try { localStorage.setItem("lang", lang); } catch { /* private mode */ }
  translate();
  if (wasm) show();
};
$("actions").onclick = (e) => {
  const name = e.target.dataset?.do;
  if (!name || busy || !wasm) return;
  if (name === "restart") { cutText = null; start(); return; }
  const list = ACTIONS[name]();
  if (list) play(list);
  else $("what").textContent = t("nothingToFind");
};
$("form").onsubmit = (e) => {
  e.preventDefault();
  if (wasm && $("sql").value.trim()) play(db.split($("sql").value));
};
$("sql").onkeydown = (e) => {
  if (e.key === "Enter" && (e.ctrlKey || e.metaKey)) { e.preventDefault(); $("form").requestSubmit(); }
};
$("cut").onclick = () => {
  if (busy || !wasm) return;
  const state = db.state(table);
  const lost = [...state.file].filter((c) => c === "w").length;
  cutText = [lost, wasm.demo_power_cut(), state.inTransaction];
  last = null;
  show();
};
$("examples").replaceChildren(...EXAMPLES.map((sql) => {
  const b = document.createElement("button");
  b.type = "button";
  b.textContent = sql;
  b.onclick = () => { $("sql").value = sql; $("sql").focus(); };
  return b;
}));
addEventListener("resize", () => wasm && show());

translate();
$("sql").value = EXAMPLES[0];
load().then(start).catch((e) => {
  console.error(e);
  wasm = undefined;
  $("what").textContent = t("loadFailed");
});
