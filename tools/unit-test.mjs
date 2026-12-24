// Tests of the frontend's plain logic, without the app: node tools/unit-test.mjs
import * as esbuild from "esbuild";
import assert from "node:assert/strict";
import { test } from "node:test";

// What the modules expect of a browser.
globalThis.window = globalThis;
const kept = new Map();
globalThis.localStorage = { getItem: (k) => kept.get(k) ?? null, setItem: (k, v) => void kept.set(k, String(v)), removeItem: (k) => void kept.delete(k) };

let standIns = 0;
/** A module of src/ and what it imports, as this Node can load it. `instead`: what to give for an import (by how it's
 *  written there: "./api"), in place of the module itself. */
async function load(file, instead = {}) {
  const at = `standIns${standIns++}`;
  globalThis[at] = instead;
  const plugin = {
    name: "stand-ins",
    setup(b) {
      b.onResolve({ filter: /.*/ }, (a) => (a.path in instead ? { path: a.path, namespace: "instead" } : null));
      b.onLoad({ filter: /.*/, namespace: "instead" }, (a) => ({ contents: `module.exports = globalThis.${at}[${JSON.stringify(a.path)}];`, loader: "js" }));
    },
  };
  const r = await esbuild.build({ entryPoints: [`src/${file}`], bundle: true, format: "esm", platform: "neutral", mainFields: ["module", "main"], write: false, logLevel: "error", plugins: [plugin] });
  return import(`data:text/javascript;base64,${Buffer.from(r.outputFiles[0].contents).toString("base64")}`);
}

const sig = await load("sigtext.ts");
const Dr = await load("drafts.ts");
const Hits = await load("hits.ts");
const { Drafts, sameParagraph } = Dr;

// ---------------------------------------------------------------- what's said about a signature

const signature = (more = {}, check = {}) => ({
  i: 0, name: "Sig", page: 0, signed: true, changed: false, pages: "same", invalidAt: 0, mdp: 0, lock: false, end: 9, reason: "", location: "", m: "", sub: "",
  ...more,
  check: { intact: true, trust: "trusted", detail: "", signer: "Asha", issuer: "", email: "", timestamp: 0, timestampTrusted: false, tsa: "", ...check },
});

test("nothing saved after the signature: the document is unaltered", () => {
  const s = signature();
  assert.equal(sig.verdictOf(s), "valid");
  assert.match(sig.describe(s, "Windows"), /the document hasn't been altered/);
  assert.equal(sig.barText([s]), "Signed by Asha. The signature is valid.");
});

test("something saved after it: only the pages' own content is said to be unchanged", () => {
  for (const check of [{}, { trust: "unknown" }]) {
    const s = signature({ changed: true }, check);
    const said = `${sig.describe(s, "Windows")} ${sig.barText([s])}`;
    assert.doesNotMatch(said, /what the pages show hasn't|pages are unchanged|document hasn't/);
    assert.match(sig.describe(s, "Windows"), /can cover/);
    assert.match(sig.barText([s]), /after signing/);
  }
});

test("a second signature covers what came before it: the bar needn't say more", () => {
  assert.equal(sig.barText([signature({ changed: true }), signature({ i: 1 })]), "Signed by Asha. All signatures are valid.");
});

test("pages changed, or not to be told", () => {
  assert.equal(sig.verdictOf(signature({ changed: true, pages: "changed" })), "warn");
  assert.equal(sig.verdictOf(signature({ changed: true, pages: "unknown" })), "warn");
  assert.equal(sig.verdictOf(signature({ changed: true, pages: undefined })), "warn");
  assert.equal(sig.verdictOf(signature({ changed: true, pages: "changed", mdp: 3 })), "invalid");
  assert.equal(sig.verdictOf(signature({ changed: true, mdp: 1 })), "invalid");
  assert.match(sig.barText([signature({ changed: true, pages: "changed" })]), /was changed after signing/);
});

// ---------------------------------------------------------------- text typed that isn't in the document yet

const draft = (results, src = 0) => {
  const d = { src, writes: 0, write: async () => (d.writes++, await null, results.length > 1 ? results.shift() : results[0]) };
  return d;
};

test("settling writes what's open, and keeps what can't be written", async () => {
  const list = new Drafts();
  const good = draft([true]), bad = draft([false, true]);
  list.add(good);
  list.add(bad);
  assert.equal(await list.settle(), false);
  assert.deepEqual(list.all(), [bad]);
  assert.equal(bad.failed, true);
  assert.equal(await list.settle(), true);
  assert.equal(list.all().length, 0);
});

test("a write under way isn't started twice, and is waited for", async () => {
  const list = new Drafts();
  let done;
  const d = { src: 0, writes: 0, write: () => (d.writes++, new Promise((r) => (done = r))) };
  list.add(d);
  const first = list.put(d);
  const settled = list.settle();
  await new Promise((r) => setTimeout(r));
  done(true);
  assert.equal(await first, true);
  assert.equal(await settled, true);
  assert.equal(d.writes, 1);
});

test("two are written one after the other", async () => {
  const list = new Drafts();
  const log = [];
  for (const name of ["a", "b"]) list.add({ src: 0, write: async () => (log.push(`${name} starts`), await new Promise((r) => setTimeout(r, 5)), log.push(`${name} ends`), true) });
  assert.equal(await list.settle(), true);
  assert.deepEqual(log, ["a starts", "a ends", "b starts", "b ends"]);
});

test("one that throws counts as not written", async () => {
  const list = new Drafts();
  list.add({ src: 0, write: async () => Promise.reject(new Error("no")) });
  assert.equal(await list.settle(), false);
  assert.equal(list.all().length, 1);
});

test("other edits under way are waited for, and one refused is told once", async () => {
  const list = new Drafts();
  void list.track(Promise.resolve(false));
  assert.equal(await list.settle(), false);
  assert.equal(await list.settle(), true);
});

test("closing without it: not tried again, and still there when the close is cancelled", async () => {
  const list = new Drafts();
  const d = draft([false]);
  list.add(d);
  await list.settle();
  list.leaveOut(true);
  assert.equal(await list.settle(), true);
  assert.equal(d.writes, 1);
  assert.deepEqual(list.all(), [d]);
  list.leaveOut(false);
  assert.equal(await list.settle(), false);
});

test("a tab that's gone writes nothing more", async () => {
  const list = new Drafts();
  const d = draft([true]);
  list.add(d);
  list.clear();
  assert.equal(await list.put(d), true);
  assert.equal(d.writes, 0);
});

test("while the file is saved nothing typed is written; after it, it is, on its page's new place", async () => {
  const list = new Drafts();
  const went = [];
  const typed = (src, more = {}) => {
    const d = { src, write: async () => (went.push(d.src), true), ...more };
    list.add(d);
    return d;
  };
  const release = await list.hold();
  assert.equal(list.held, true);
  const a = typed(2), gone = typed(0), open = typed(3, { typing: () => true });
  const put = list.put(a);
  const undone = typed(4);
  const put4 = list.put(undone);
  const putOpen = list.put(open);
  void list.put(gone);
  await new Promise((r) => setTimeout(r, 5));
  assert.deepEqual(went, []);
  assert.equal(list.writing(a), false, "it can still be left out");
  list.drop(undone);
  // The save took page 1 out.
  list.moved((src) => (src ? src - 1 : undefined));
  release();
  assert.equal(await put, true);
  assert.equal(await put4, true);
  assert.equal(await putOpen, false, "typed in again by now: not taken away");
  assert.deepEqual(went, [1]);
  assert.deepEqual(list.all(), [open]);
  assert.ok(!open.failed);
  assert.equal(open.src, 2);
  open.typing = () => false;
  assert.equal(await list.settle(), true);
  assert.deepEqual(went, [1, 2]);
});

test("a save waits for the text being written, not for what waits for the save", async () => {
  const list = new Drafts();
  let done;
  const d = { src: 0, write: () => new Promise((r) => (done = r)) };
  list.add(d);
  void list.put(d);
  await new Promise((r) => setTimeout(r));
  let held = false;
  const hold = list.hold().then((r) => ((held = true), r));
  const next = draft([true]);
  list.add(next);
  void list.put(next);
  await new Promise((r) => setTimeout(r, 5));
  assert.equal(held, false);
  done(true);
  const release = await hold;
  assert.equal(next.writes, 0);
  release();
  assert.equal(await list.settle(), true);
  assert.equal(next.writes, 1);
});

test("the nearest of those alike", () => {
  const { nearest } = Dr;
  const list = [{ r: [0, 0], t: "a" }, { r: [50, 50], t: "a" }, { r: [49, 49], t: "b" }];
  assert.equal(nearest(list, [48, 48], (x) => x.t === "a"), list[1]);
  assert.equal(nearest(list, [0, 0], (x) => x.t === "c"), null);
});

test("a paragraph is found again after the page changed around it", () => {
  const p = (t, y, s = 10) => ({ t, s, r: [50, y, 200, y + 12] });
  const was = p("Total", 100);
  assert.equal(sameParagraph([p("Other", 100), p("Total", 130), p("Total", 400)], was).r[1], 130);
  assert.equal(sameParagraph([p("Totals", 100)], was), null);
  assert.equal(sameParagraph([], was), null);
});

// ---------------------------------------------------------------- finding words

const { searchFlow } = await load("reflow/find.ts");
const words = await load("words.ts");
const plain = { matchCase: false, wholeWord: false, regex: false };
const whole = { ...plain, wholeWord: true };
const pattern = { ...plain, regex: true };
/** What's found in a paragraph of Read mode. */
const all = (text, q, o) => searchFlow({ blocks: [{ k: "p", runs: [{ t: text }] }] }, q, o).hits.map((h) => text.slice(h.from, h.to));

test("a pattern that matches nothing at all ends, whatever the text starts with", () => {
  for (const text of ["\u{1F600}abc", "ab\u{1F600}cd", "", "\u{1F600}"])
    for (const q of ["^", "x*", "(?=b)", "$", "\\b"]) assert.deepEqual(all(text, q, pattern), []);
  assert.deepEqual(all("a\u{1F600}aa", "a*", pattern), ["a", "aa"]);
});

test("whole words in every script, and not parts of longer ones", () => {
  for (const w of ["hello", "caf\u00e9", "cafe\u0301", "\u6771\u4eac", "\u043f\u0440\u0438\u0432\u0435\u0442", "\u0928\u092e\u0938\u094d\u0924\u0947", "x_1"]) {
    assert.deepEqual(all(w, w, whole), [w], w);
    assert.deepEqual(all(`(${w}), ${w}.`, w, whole), [w, w], w);
    assert.deepEqual(all(`a${w} ${w}b`, w, whole), [], w);
  }
  assert.deepEqual(all("cafe\u0301", "cafe", whole), []);
  assert.deepEqual(all("\u043a\u043e\u0442\u044b \u043a\u043e\u0442", "\u043a\u043e\u0442|\u043a\u043e\u0442\u044b", { ...whole, regex: true }).length, 2);
  assert.deepEqual(all("costs $5, or (x) then", "$5", whole), ["$5"]);
});

test("a pattern that isn't one is refused, also when what's put round it would mend it", () => {
  for (const q of ["(", "a)(b", "[", "*"]) {
    assert.equal(words.findPattern(q, { ...whole, regex: true }), null, q);
    assert.notEqual(words.findPattern(q, whole), null, q);
  }
});

// ---------------------------------------------------------------- names of files made together

const Names = await load("names.ts");
const { ownNames } = Names;

test("no two files get one name, as the system tells names apart", () => {
  const low = (n) => n.toLowerCase();
  assert.deepEqual(ownNames(["Summary", "SUMMARY"], low), ["Summary", "SUMMARY (2)"]);
  assert.deepEqual(ownNames(["Summary", "SUMMARY"]), ["Summary", "SUMMARY"]);
  assert.deepEqual(ownNames(["A", "A", "A (2)"]), ["A", "A (3)", "A (2)"]);
  assert.deepEqual(ownNames(["A (2)", "a", "a", "a"], low), ["A (2)", "a", "a (3)", "a (4)"]);
});

// ---------------------------------------------------------------- finding in pages

const box = (value) => ({ value });
/** search.ts with an engine that answers when told. */
async function searching(order, view = 0) {
  const asked = [];
  const api = { cancel: async () => {}, search: async (doc, needle, opts, sid, on) => void asked.push({ doc, needle, opts, on }) };
  const S = await load("search.ts", { "./api": { api, newId: () => asked.length + 1 }, "./store": { storeItem() {} } });
  const drawn = [];
  const tab = {
    search: box(null), page: box(view), info: box({ docId: 7, pageCount: 3 }), edits: box({ order, rot: [0, 0, 0] }),
    viewer: { setSearchHits: (hits, active) => drawn.push({ hits: hits.size, active }), revealHit() {} },
  };
  const go = async (q, more = {}) => {
    S.runSearch(tab, q, S.reveal, () => {}, { delay: 0, ...more });
    await new Promise((r) => setTimeout(r, 5));
    return asked.at(-1);
  };
  return { S, tab, drawn, go };
}
const hit = (page, n = 1) => ({ kind: "hits", page, hits: Array.from({ length: n }, () => [0, 0, 1, 0, 0, 1, 1, 1]), snippets: [] });
const end = { kind: "done", error: null, limited: false };

test("hits on deleted pages aren't counted, and come back with the page", async () => {
  const { S, tab, go } = await searching([0, 2]);
  const ask = await go("x");
  ask.on(hit(1, 2));
  ask.on(end);
  assert.equal(tab.search.value.total, 0);
  assert.equal(tab.search.value.active, null);
  tab.edits.value = { order: [0, 1, 2], rot: [0, 0, 0] };
  S.pagesMoved(tab);
  assert.equal(tab.search.value.total, 2);
  S.stepSearch(tab, 1);
  assert.deepEqual(tab.search.value.active, { page: 1, index: 0 });
});

test("hits go in the order the pages are shown, from the page in view, forwards and back", async () => {
  const { S, tab, go } = await searching([2, 0, 1], 1);
  const ask = await go("x");
  assert.equal(ask.opts.start, 0);
  for (const p of [2, 1, 0]) ask.on(hit(p));
  ask.on(end);
  assert.deepEqual(tab.search.value.pages, [2, 0, 1]);
  assert.equal(tab.search.value.active.page, 0);
  assert.equal(S.ordinal(tab.search.value, tab.search.value.active), 1);
  const next = [];
  for (const dir of [1, 1, 1, -1, -1]) next.push((S.stepSearch(tab, dir), tab.search.value.active.page));
  assert.deepEqual(next, [1, 2, 0, 2, 1]);
});

test("the first hit is shown once the pages before it (as shown) are searched", async () => {
  const { tab, go } = await searching([2, 0, 1]);
  const ask = await go("x");
  ask.on(hit(1));
  ask.on({ kind: "scanned", from: 1, to: 2 });
  assert.equal(tab.search.value.active, null);
  ask.on({ kind: "scanned", from: 0, to: 1 });
  assert.equal(tab.search.value.active, null);
  ask.on({ kind: "scanned", from: 2, to: 3 });
  assert.deepEqual(tab.search.value.active, { page: 1, index: 0 });
});

test("a new search that finds nothing (or fails) leaves nothing drawn from the last", async () => {
  for (const how of [end, { kind: "done", error: "no", limited: false }]) {
    const { drawn, go } = await searching([0, 1, 2]);
    const first = await go("match");
    first.on(hit(0));
    first.on(end);
    assert.equal(drawn.at(-1).hits, 1);
    (await go("missing")).on(how);
    assert.deepEqual(drawn.at(-1), { hits: 0, active: null });
  }
});

test("a search under way goes on in the new document after a save", async () => {
  const { S, tab, go } = await searching([1, 2]);
  (await go("x", { snippets: true })).on(hit(1));
  tab.info.value = { docId: 8, pageCount: 2 };
  tab.edits.value = { order: [0, 1], rot: [0, 0] };
  S.searchAgain(tab);
  await new Promise((r) => setTimeout(r, 5));
  assert.equal(tab.search.value.total, 0);
  assert.equal(tab.search.value.wantSnippets, true);
});

// ---------------------------------------------------------------- Markdown: saving, and the pages made of it

const later = () => {
  let done, fail;
  const p = new Promise((a, b) => ((done = a), (fail = b)));
  return { p, done, fail };
};
const tick = () => new Promise((r) => setTimeout(r, 2));

async function markdown() {
  const { signal } = await load("../node_modules/@preact/signals-core/dist/signals-core.mjs");
  const calls = { writes: [], previews: [], closed: [], adopted: [] };
  const tab = { key: "t1", path: "a.md", name: "a.md", docChanged: box(false), info: box({ docId: 1 }), viewer: null };
  const tabs = signal([tab]);
  let override;
  const api = {
    markdownRead: async () => ({ text: "one", bom: false, encoding: null }),
    markdownSave: (path, text) => (calls.writes.push({ text, ...later() }), calls.writes.at(-1).p),
    markdownPreview: (path, text) => (calls.previews.push({ text, ...later() }), calls.previews.at(-1).p),
    close: async (id) => void calls.closed.push(id),
  };
  const M = await load("markdown.ts", {
    "@preact/signals": { signal }, "./api": { api }, "@tauri-apps/plugin-dialog": {}, "./panes": { pane: box(null) },
    "./pages": { setSaveOverride: (f) => (override = f), adoptSaved: async (t, next) => { await null; t.info.value = next; calls.adopted.push(next.docId); } },
    "./store": { tabs, showToast() {}, isMarkdown: () => true, baseName: (p) => p, openFiles() {} },
  });
  await M.loadMdSource(tab);
  return { M, tab, tabs, calls, save: (as) => override(tab, as) };
}

test("typing on while the file is written: that's still to be saved, and is written after it", async () => {
  const { M, tab, calls } = await markdown();
  M.mdInput(tab, "two");
  const first = M.saveMarkdown(tab);
  await tick();
  M.mdInput(tab, "three");
  const second = M.saveMarkdown(tab);
  await tick();
  assert.deepEqual(calls.writes.map((w) => w.text), ["two"]);
  calls.writes[0].done();
  assert.equal(await first, false);
  assert.equal(tab.docChanged.value, true);
  await tick();
  calls.writes[1].done();
  assert.equal(await second, true);
  assert.equal(calls.writes[1].text, "three");
  assert.equal(tab.docChanged.value, false);
});

test("typed back to what was saved before: not saved, if another text is in the file by now", async () => {
  const { M, tab, calls } = await markdown();
  M.mdInput(tab, "two");
  const first = M.saveMarkdown(tab);
  await tick();
  M.mdInput(tab, "one");
  calls.writes[0].done();
  await first;
  assert.equal(tab.docChanged.value, true);
});

test("a copy as PDF is made of the latest text", async () => {
  const { M, tab, calls, save } = await markdown();
  M.mdInput(tab, "two");
  const saved = save(true);
  await tick();
  assert.equal(calls.previews.at(-1).text, "two");
  assert.equal(calls.adopted.length, 0);
  calls.previews.at(-1).done({ docId: 2 });
  assert.equal(await saved, null);
  assert.deepEqual([tab.info.value.docId, tab.docChanged.value, calls.writes.length], [2, true, 0]);
  const failed = (M.mdInput(tab, "three"), save(true));
  for (let i = 0; i < 6; i++) (await tick(), calls.previews.at(-1).fail(new Error("no")));
  assert.equal(await failed, false);
});

test("pages made for a tab that's closed by then are let go", async () => {
  const { M, tab, tabs, calls, save } = await markdown();
  M.mdInput(tab, "two");
  void save(true);
  await tick();
  tabs.value = [];
  calls.previews.at(-1).done({ docId: 2 });
  await tick();
  assert.deepEqual([calls.closed, calls.adopted], [[2], []]);
});

// ---------------------------------------------------------------- Compare: what it opens, it closes

test("a file that opens after Compare is closed is closed too, once", async () => {
  const closed = [], opens = [], sized = [];
  const api = {
    open: () => (opens.push(later()), opens.at(-1).p), close: async (id) => void closed.push(id),
    pageSizes: async (id) => (sized.push(id), []), compareStop: async () => {}, compareRun: async () => ({}),
  };
  const C = await load("compare.ts", {
    "@preact/signals": await load("../node_modules/@preact/signals-core/dist/signals-core.mjs"), "./api": { api, newId: () => 1 },
    "./store": { activeKey: box(""), baseName: (p) => p, closeKey: (k, f) => f(), leaveHome() {}, setCompareKey() {}, settings: box({}), tabs: box([]), updateSettings() {} },
  });
  void C.startCompare("a.pdf", "b.pdf");
  C.closeCompare();
  void C.startCompare("c.pdf", "d.pdf");
  opens[0].done({ docId: 99 });
  await tick();
  assert.deepEqual([closed, sized], [[99], []]);
  opens[1].done({ docId: 5 });
  await tick();
  opens[2].done({ docId: 6 });
  await tick();
  C.closeCompare();
  assert.deepEqual(closed, [99, 5, 6]);
});

// ---------------------------------------------------------------- Android: whose place in the file it is

const R = await load("mobile/records.ts", { "./native": { native: {} }, "./state": { load: (k, d) => d, save() {} } });

test("files alike in name, pages and title, but not in contents or place, are two", () => {
  const scan = (more) => ({ name: "scan.pdf", pages: 5, title: "", fp: "f1", uri: "content://a", ...more });
  const id = R.openedRecord(undefined, { ...scan(), copy: "", lasting: true, format: "PDF", page: 0, frac: 0, mode: "pages", at: 1 });
  const other = (more) => R.findRecord(scan(more))?.id;
  assert.equal(other({ fp: "f2", uri: "content://b" }), undefined);
  assert.equal(other({ fp: "f2" }), id, "edited where it is");
  assert.equal(other({ uri: "content://b", name: "renamed.pdf" }), id, "the same file, renamed");
  assert.equal(other({ fp: "", uri: "content://b" }), id, "contents not known");
});

// ---------------------------------------------------------------- what Redact says it found

test("nothing found, but not everywhere: that's said too", () => {
  const { foundText } = Hits;
  const r = (more) => foundText({ count: 0, pages: 0, limited: false, partial: false, unchecked: false, ...more });
  assert.equal(r({}), "Nothing found.");
  assert.match(r({ partial: true }), /some pages couldn't be searched/);
  assert.match(r({ limited: true }), /stopped at the limit/);
  assert.match(r({ unchecked: true }), /Nothing certain/);
  assert.match(r({ unchecked: true, partial: true }), /some pages couldn't be searched/);
  assert.match(r({ count: 2, pages: 1 }), /^2 found on 1 page$/);
  const both = r({ count: 3, pages: 2, limited: true, partial: true });
  assert.match(both, /^3 found on 2 pages/);
  assert.match(both, /stopped at the limit/);
  assert.match(both, /couldn't be searched/);
});

// ---------------------------------------------------------------- a signed file: which signatures a yes was for

test("a yes to changing a signed file is for the signatures it had", () => {
  const a = signature({ end: 100 }), b = signature({ i: 1, name: "Second", end: 200 }), empty = signature({ i: 2, signed: false });
  const told = new Set(sig.signedKeys([a]));
  assert.equal(sig.asksFor([a, empty], told), false);
  assert.equal(sig.asksFor([a, b], told), true);
  assert.equal(sig.asksFor([a], new Set()), true);
  assert.equal(sig.asksFor([empty], new Set()), false);
  assert.equal(sig.asksFor([], new Set()), false);
  // The check failed: it can't be told that the file isn't signed.
  assert.equal(sig.asksFor(null, new Set()), true);
  assert.equal(sig.asksFor(null, told), true);
});

// ---------------------------------------------------------------- files that a question named

test("only files that were asked about are replaced", () => {
  const { notAsked } = Names;
  const key = (p) => p.toLowerCase();
  assert.deepEqual(notAsked(["C:/a - 1.pdf"], null, key), ["C:/a - 1.pdf"]);
  assert.deepEqual(notAsked(["C:/a - 1.pdf"], ["c:/A - 1.pdf"], key), []);
  assert.deepEqual(notAsked(["C:/a - 1.pdf", "C:/a - 4.pdf"], ["C:/a - 1.pdf"], key), ["C:/a - 4.pdf"]);
  assert.deepEqual(notAsked([], null, key), []);
});

// ---------------------------------------------------------------- saving: nothing changes meanwhile

test("changes on their way are in the file first, and none is taken while it's written", async () => {
  const on = [];
  const A = await load("api.ts", {
    "@tauri-apps/api/core": { Channel: class {}, invoke: (cmd, a) => (on.push({ cmd, a, ...later() }), on.at(-1).p) },
    "@tauri-apps/api/window": { getCurrentWindow: () => ({}) }, "./errors": { logFailure() {} },
  });
  void A.api.docUndo(1, false).catch(() => {});
  let holding = false;
  const hold = A.holdChanges(1).then((r) => ((holding = true), r));
  await tick();
  assert.equal(holding, false);
  await assert.rejects(async () => A.api.docUndo(1, true), /being saved/);
  void A.api.docUndo(2, false);
  assert.equal(on.length, 2);
  on[0].fail(new Error("refused"));
  const release = await hold;
  void A.api.annots(1, 0).catch(() => {});
  assert.equal(on.length, 3);
  release();
  release();
  void A.api.docUndo(1, true);
  assert.equal(on.length, 4);
});

// ---------------------------------------------------------------- redaction: where the removed words still are

test("removed words elsewhere are told by place, for the pages as they're shown", async () => {
  const L = await load("leftovers.ts");
  const place = (kind, page, word = "4417", text = `about ${word}`) => ({ kind, page, word, text });
  // Page 2 of the file was deleted from view, and page 0 is shown last.
  const f = L.leftFound({ pages: [[0, ["4417"]], [2, ["4417"]], [3, ["Smith", "4417"]]], places: [place("comment", 2), place("comment", 0), place("bookmark", null), place("odd", null)], unread: [2, 1] }, [3, 1, 0]);
  assert.deepEqual(f.pages, [{ view: 0, words: ["Smith", "4417"] }, { view: 2, words: ["4417"] }]);
  assert.deepEqual(f.groups.map((g) => g.name), ["1 bookmark", "1 comment", "1 other place"]);
  assert.equal(f.groups[1].places[0].page, 2);
  assert.deepEqual(f.unread, [1]);
  assert.deepEqual(f.words, ["4417", "Smith"]);
  assert.equal(L.leftText(f), "1 bookmark, 1 comment, 1 other place and 2 pages");
  assert.equal(L.isClean(f), false);
});

test("a check that didn't see everything isn't taken for a clean one", async () => {
  const L = await load("leftovers.ts");
  const none = L.leftFound({ pages: [], places: [], unread: [] }, [0, 1]);
  assert.equal(L.isClean(none), true);
  assert.match(L.leftToast(none, 2, false), /^the words weren't found elsewhere \(pictures and attached files aren't read\)$/);
  assert.match(L.leftToast(none, 300, true), /^the first 300 words and phrases weren't found/);
  assert.match(L.leftToast(none, 0, false), /no words to look for/);
  assert.match(L.leftToast(null, 2, false), /couldn't be checked/);
  const unread = L.leftFound({ pages: [], places: [], unread: [1] }, [0, 1]);
  assert.equal(L.isClean(unread), false);
  assert.match(L.leftToast(unread, 2, false), /1 page couldn't be read/);
  assert.match(L.leftToast(L.leftFound({ pages: [[1, ["x"]]], places: [], unread: [] }, [0, 1]), 1, false), /still in page 2: see the Redact pane/);
});

// ---------------------------------------------------------------- titles at the top of every page

test("large titles that differ by their number are kept; running headers and page numbers aren't", async () => {
  const M = await load("reflow/model.ts");
  const line = (t, y, z) => ({ t: "p", x: [60, y, 60 + t.length * z * 0.5, y + z * 1.2], l: [{ x: [60, y, 60 + t.length * z * 0.5, y + z * 1.2], s: [[t, z, 0]] }] });
  const book = (top, z) => Array.from({ length: 6 }, (_, i) => ({ w: 595, h: 842, b: [line(top(i + 1), 30, z), line(`Some text of page ${i + 1} that goes on for a while, as body text does.`, 200, 12), line(`Page ${i + 1} of 6`, 810, 9)] }));
  const heads = (pages) => M.buildFlow([0, 1, 2, 3, 4, 5], pages).blocks.map((b) => M.textOf(b)).filter((t) => !/^Some text/.test(t));
  assert.deepEqual(heads(book((n) => `Chapter ${n}`, 24)), [1, 2, 3, 4, 5, 6].map((n) => `Chapter ${n}`));
  assert.deepEqual(heads(book((n) => `Yearly report, page ${n}`, 10)), []);
  assert.deepEqual(heads(book(() => "Company name", 24)), []);
});
