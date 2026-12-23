// What only shows in the real app (Windows): text that's being typed is never lost (saving, scrolling, closing and moving a
// tab), changes while a file is saved, finding, redacting, selecting.
//   node tools/app-test.mjs [path of paginaut.exe]        (a debug build: src-tauri/target/debug/paginaut.exe)
//   ONLY=finding,selecting node tools/app-test.mjs        (some parts only)
// Starts its own Paginaut on copies of testfiles/, and closes it. Your settings, recent files and error log are set aside
// while it runs and put back after (from the folder it names, should it be stopped halfway). Paginaut mustn't be running:
// a second one would hand its files to the first. The writes that fail or take long are made to, in the page.
// The signed file and the scanned one come from dsc_test and select_test (cargo build --release --examples); without
// them their parts are skipped.
import { spawn, spawnSync, execSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";

const root = path.resolve(import.meta.dirname, "..");
const exe = path.resolve(process.argv[2] ?? path.join(root, "src-tauri/target/debug/paginaut.exe"));
if (/paginaut\.exe/i.test(execSync("tasklist").toString())) {
  console.error("Paginaut is running: close it first.");
  process.exit(2);
}
const port = 9334;
const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "paginaut-app-"));
const copy = (from, to) => {
  const p = path.join(tmp, to);
  fs.copyFileSync(path.join(root, "testfiles", from), p);
  return p;
};
const wait = (ms) => new Promise((r) => setTimeout(r, ms));
const files = [copy("outline-links.pdf", "text.pdf"), copy("form.pdf", "form.pdf"), copy("text-1000.pdf", "long.pdf"), copy("outline-links.pdf", "move.pdf"), copy("outline-links.pdf", "turn.pdf"),
  copy("text-1000.pdf", "close.pdf"), copy("text-1000.pdf", "slow.pdf"),
  ...["del.pdf", "saving.pdf", "find.pdf", "redact.pdf", "count.pdf", "boxes.pdf", "paras.pdf", "split.pdf"].map((n) => copy("outline-links.pdf", n)), copy("form.pdf", "fields.pdf"), copy("form.pdf", "typing.pdf"),
  copy("markdown/sample.md", "notes.md")];
/** Files that an engine suite makes: the one called `name`, opened as `to`. */
const made = (example, args, name, to) => {
  const suite = path.join(root, `src-tauri/target/release/examples/${example}.exe`);
  if (!fs.existsSync(suite)) return;
  const dir = fs.mkdtempSync(path.join(tmp, "made-"));
  spawnSync(suite, [...args, dir], { stdio: "ignore" });
  if (!fs.existsSync(path.join(dir, name))) return;
  fs.copyFileSync(path.join(dir, name), path.join(tmp, to));
  files.push(path.join(tmp, to));
};
made("dsc_test", [path.join(root, "testfiles/outline-links.pdf")], "dsc-signed-1.pdf", "signed.pdf");
made("select_test", [path.join(root, "testfiles")], "flyer-read.pdf", "flyer.pdf");
const file = (name) => fs.readFileSync(files.find((f) => f.endsWith(name)));
// What Paginaut keeps outside its browser profile: moved aside, so that it starts as new, and put back at the end.
const kept = [
  [path.join(process.env.APPDATA, "app.paginaut.reader"), "storage.json"],
  [path.join(process.env.LOCALAPPDATA, "app.paginaut.reader/logs"), "running"],
  [path.join(process.env.LOCALAPPDATA, "app.paginaut.reader/logs"), "paginaut.log"],
].map(([dir, name]) => ({ from: path.join(dir, name), to: path.join(tmp, `kept-${name}`) }));
console.log(`(your settings are kept in ${tmp} meanwhile)`);
for (const k of kept) if (fs.existsSync(k.from)) fs.copyFileSync(k.from, k.to), fs.rmSync(k.from);
const putBack = () => {
  for (const k of kept) fs.existsSync(k.to) ? fs.copyFileSync(k.to, k.from) : fs.rmSync(k.from, { force: true });
};
const app = spawn(exe, files, {
  env: { ...process.env, WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS: `--remote-debugging-port=${port}`, WEBVIEW2_USER_DATA_FOLDER: path.join(tmp, "profile") },
  stdio: "ignore",
});

let failures = 0;
const check = (name, ok, got) => {
  console.log(`${ok ? "PASS" : "FAIL"} ${name}${ok ? "" : `: ${JSON.stringify(got)}`}`);
  if (!ok) failures++;
};

/** The app's window over the DevTools protocol. */
async function connect(which = () => true) {
  for (let i = 0; i < 120; i++) {
    try {
      const page = (await (await fetch(`http://127.0.0.1:${port}/json`)).json()).find((t) => t.type === "page" && !t.url.startsWith("edge://") && which(t));
      if (page) {
        const ws = new WebSocket(page.webSocketDebuggerUrl);
        await new Promise((r, no) => (ws.addEventListener("open", r), ws.addEventListener("error", no)));
        return ws;
      }
    } catch {}
    await wait(250);
  }
  throw new Error("the app didn't start");
}

// Runs in the page: failing and slow writes, and ways to press things.
const helpers = () => {
  const real = window.fetch.bind(window);
  const T = (window.T = { calls: [], fail: false, slow: 0, refuse: false });
  const answer = (v, bad) => new Response(JSON.stringify(v), { headers: { "Tauri-Response": bad ? "error" : "ok", "content-type": "application/json" } });
  window.fetch = async (u, o) => {
    const s = String(u?.url ?? u);
    if (!s.includes("ipc.localhost")) return real(u, o);
    const c = decodeURIComponent(s.split("/").pop());
    T.calls.push(c);
    if (c === "edit_text" || c === "annot_edit") {
      if (T.slow) await new Promise((r) => setTimeout(r, T.slow));
      if (T.fail) return answer("test failure", true);
    }
    if (/^save_/.test(c) && T.gate) {
      await T.gate;
      const r = await real(u, o);
      setTimeout(T.done, 700);
      return r;
    }
    if (/^save_/.test(c) && T.slowSave) await new Promise((r) => setTimeout(r, T.slowSave));
    if (c === "plugin:dialog|save") return answer(T.saveTo ?? null);
    if (c === "signatures" && T.sigs) {
      await new Promise((r) => setTimeout(r, T.sigs.slow ?? 0));
      if (T.sigs.fail) return answer("test failure", true);
      const list = await (await real(u, o)).json();
      return answer([...list, ...(T.sigs.more ?? []).map((m) => ({ ...list[0], ...m }))]);
    }
    if (c === "widget_set" && T.refuse) return answer({ accepted: false, changed: false });
    return real(u, o);
  };
  T.w = (ms) => new Promise((r) => setTimeout(r, ms));
  T.shown = (sel) => [...document.querySelectorAll(sel)].filter((e) => e.getClientRects().length && e.closest("[hidden]") === null && e.checkVisibility());
  T.tab = (n) => [...document.querySelectorAll(".tab[data-tab]")].find((t) => t.innerText.includes(n));
  T.tabs = () => [...document.querySelectorAll(".tab[data-tab]")].map((t) => t.innerText.trim());
  T.close = async (n) => (T.tab(n).querySelector("button,.x,[title^=Close]").click(), await T.w(900));
  T.press = async (t) => {
    const b = T.shown("button").find((b) => b.innerText.trim() === t);
    b?.click();
    await T.w(500);
    return !!b;
  };
  T.asks = () => T.shown("button").map((b) => b.innerText.trim()).filter((t) => /^(Stay open|Close without it|Don.t save|Cancel)$/.test(t)).join();
  T.toast = () => [...document.querySelectorAll(".toast")].map((t) => t.innerText).join(" | ");
  T.save = async (ms = 1200) => {
    T.calls.length = 0;
    (document.activeElement ?? document.body).dispatchEvent(new KeyboardEvent("keydown", { key: "s", code: "KeyS", ctrlKey: true, bubbles: true, cancelable: true }));
    await T.w(ms);
    return T.calls.includes("save") || T.calls.some((c) => /^save/.test(c));
  };
  /** Saves, and keeps the file from being written until T.letGo(), which waits until the tab shows it. */
  T.hold = async () => {
    T.gate = new Promise((r) => (T.open = r));
    T.written = new Promise((r) => (T.done = r));
    await T.save(300);
  };
  T.letGo = async () => (T.open(), await Promise.race([T.written, T.w(8000)]), (T.gate = null), await T.w(500));
  T.of = (n) => T.tab(n)?.querySelector(".dot") ? "unsaved" : "saved";
  T.pages = () => T.shown(".pagebox")[0]?.innerText.trim();
  T.boxes = (sel) => T.shown(sel).map((b) => b.value ?? b.innerText);
  T.words = async (name) => {
    const doc = await __TAURI_INTERNALS__.invoke("open_document", { path: T.paths.find((p) => p.endsWith(name)) }).catch((e) => String(e));
    if (typeof doc === "string") return doc;
    const paras = await __TAURI_INTERNALS__.invoke("paragraphs", { doc: doc.docId, page: 0 });
    void __TAURI_INTERNALS__.invoke("close_document", { doc: doc.docId });
    return paras.map((p) => p.t).join(" ¶ ");
  };
  T.at = (sel, i = 0) => {
    const e = T.shown(sel).filter((e) => { const r = e.getBoundingClientRect(); return r.top > 130 && r.bottom < innerHeight - 40; })[i];
    if (!e) return null;
    const r = e.getBoundingClientRect();
    return [Math.round(r.x + Math.min(30, r.width / 2)), Math.round(r.y + r.height / 2)];
  };
  return "ready";
};

try {
  const ws = await connect();
  let seq = 0;
  const pending = new Map();
  ws.addEventListener("message", (m) => {
    const msg = JSON.parse(m.data);
    pending.get(msg.id)?.(msg);
    pending.delete(msg.id);
  });
  // The app gone (closed by someone, or crashed): said, instead of waiting for answers for ever.
  let gone = null;
  app.on("exit", (code, signal) => (gone ??= `the app ended by itself (${signal ?? `0x${(code >>> 0).toString(16)}`})`));
  ws.addEventListener("close", () => setTimeout(() => {
    gone ??= "the app's window closed";
    for (const r of pending.values()) r({ gone });
    pending.clear();
  }, 500));
  const send = async (method, params = {}) => {
    const r = gone ? { gone } : await new Promise((r) => (pending.set(++seq, r), ws.send(JSON.stringify({ id: seq, method, params }))));
    if (r.gone) throw new Error(r.gone);
    return r;
  };
  const ev = async (body) => {
    const r = await send("Runtime.evaluate", { expression: `(async()=>{${body}})()`, awaitPromise: true, returnByValue: true });
    if (r.result?.exceptionDetails) throw new Error(r.result.exceptionDetails.exception?.description ?? "error in the page");
    return r.result?.result?.value;
  };
  const mouse = (type, [x, y], buttons = 1) => send("Input.dispatchMouseEvent", { type, x, y, button: "left", buttons, clickCount: 1 });
  const click = async (at) => {
    await mouse("mouseMoved", at, 0);
    await mouse("mousePressed", at);
    await mouse("mouseReleased", at, 0);
    await wait(600);
  };
  const go = async (name) => {
    await click(await ev(`T.tab('${name}').scrollIntoView({ inline: 'center' }); await T.w(200); const r = T.tab('${name}').getBoundingClientRect(); return [Math.round(r.x + 40), Math.round(r.y + r.height / 2)]`));
    const now = await ev("return document.querySelector('.tab.active,.tab[aria-selected=true],.tab.on')?.innerText.trim() ?? '?'");
    if (process.env.SHOT && !now.includes(name)) fs.writeFileSync(process.env.SHOT, Buffer.from((await send("Page.captureScreenshot", { format: "png" })).result.data, "base64"));
    if (now !== "?" && !now.includes(name)) throw new Error(`${name} isn't the tab shown (${now})`);
    await wait(300);
  };
  const type = async (text) => (await send("Input.insertText", { text }), await wait(150));
  /** One part of the test: what goes wrong in it doesn't stop the others. */
  const only = process.env.ONLY?.split(",");
  const part = async (name, run) => {
    if (only && !only.includes(name)) return;
    let timer;
    try {
      // (Not for ever: stopped from outside, the test couldn't close the app and put the settings back.)
      await Promise.race([run(), new Promise((_, no) => (timer = setTimeout(() => no(new Error("this part didn't end")), 60000)))]);
    } catch (e) {
      check(name, false, String(e));
    }
    clearTimeout(timer);
    if (!gone) await ev("T.fail = T.refuse = false; T.slow = T.slowSave = 0; T.saveTo = T.sigs = null; if (T.gate) await T.letGo(); if (T.asks()) await T.press('Cancel') || await T.press('Stay open')");
  };
  const drag = async (a, b) => {
    await mouse("mouseMoved", a, 0);
    await mouse("mousePressed", a);
    for (let i = 1; i <= 5; i++) await mouse("mouseMoved", [a[0] + ((b[0] - a[0]) * i) / 5, a[1] + ((b[1] - a[1]) * i) / 5]);
    await mouse("mouseReleased", b, 0);
    await wait(700);
  };
  for (let i = 0; i < 60 && !(await ev(`return document.querySelectorAll('.tab[data-tab]').length === ${files.length}`)); i++) await wait(250);
  await wait(1500);
  await ev(`(${helpers})(); T.paths = ${JSON.stringify(files)}`);

  /** Opens Tools › Edit text in the tab shown. */
  const editText = () => ev("await T.press('Tools'); await T.press('Edit'); await T.w(900); return T.shown('.te-para').length");
  /** Runs a command from the palette. */
  const command = async (name) => {
    await ev("document.body.dispatchEvent(new KeyboardEvent('keydown', { key: 'k', code: 'KeyK', ctrlKey: true, bubbles: true, cancelable: true })); await T.w(300)");
    await type(name);
    await send("Input.dispatchKeyEvent", { type: "keyDown", key: "Enter", code: "Enter", windowsVirtualKeyCode: 13 });
    await wait(400);
  };
  /** Puts up the text box tool and draws a box in the page shown. */
  const textBox = async (at) => {
    await ev("await T.press('Comment'); await T.press('Text')");
    await drag(at, [at[0] + 220, at[1] + 40]);
    return ev("return T.boxes('.an-edit')");
  };

  let boxes, saved, toast;
  // Two paragraphs, the first of which can't be written.
  await part("two paragraphs", async () => {
    await go("text.pdf");
    const paras = await editText();
    check("there are paragraphs to edit", paras > 2, paras);
    await click(await ev("return T.at('.te-para', 0)"));
    await type("FIRST ");
    await ev("T.fail = true");
    await ev("document.activeElement.blur(); await T.w(500)");
    await ev("T.fail = false");
    // (Its first try again, on the way to the second paragraph, still fails.)
    await ev("T.fail = true");
    await click(await ev("return T.at('.te-para', 2)"));
    await ev("await T.w(300); T.fail = false");
    const second = await ev("const b = document.activeElement; return b?.className === 'te-edit' && !b.innerText.includes('FIRST')");
    check("a second paragraph opens beside the one that failed", second, await ev("return [document.activeElement?.className, T.boxes('.te-edit')]"));
    await type("SECOND ");
    await send("Input.dispatchKeyEvent", { type: "keyDown", key: "Enter", code: "Enter", windowsVirtualKeyCode: 13, modifiers: 2 });
    await wait(1500);
    boxes = await ev("return T.boxes('.te-edit')");
    check("the first paragraph's text is still shown after the second went in", boxes.some((t) => t.includes("FIRST")), boxes);
    saved = await ev("return T.save(1800)");
    let text = await ev("const seen = T.shown('.te-para').length; return [seen, T.boxes('.te-edit')]");
    check("saving puts it in", saved && !text[1].length, [saved, text, await ev("return T.toast()")]);
    // (Read back by the app: the words are drawn with a font's own codes in the file.)
    text = await ev("await T.w(800); return T.words('text.pdf')");
    check("both are in the file", /FIRST/.test(text) && /SECOND/.test(text), String(text).slice(0, 300));
    await ev("document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })); await T.w(300)");
  });

  // A text box that can't be written, on a page scrolled away and back.
  await part("a page scrolled away", async () => {
    await go("long.pdf");
    boxes = await textBox([500, 420]);
    check("a text box opens", boxes.length === 1, boxes);
    await type("KEEP ME");
    await ev("T.fail = true; document.activeElement.blur(); await T.w(500)");
    boxes = await ev("return T.boxes('.an-edit')");
    check("a text box that can't be written stays", boxes.join() === "KEEP ME", boxes);
    await ev("const v = T.shown('.viewer')[0]; T.top = v.scrollTop; v.scrollTop += 9000; await T.w(900); v.scrollTop = T.top; await T.w(900)");
    boxes = await ev("return T.boxes('.an-edit')");
    check("it's there again after scrolling away and back", boxes.join() === "KEEP ME", boxes);

    // Saving says it didn't.
    saved = await ev("return T.save()");
    toast = await ev("return T.toast()");
    check("saving says the file wasn't saved", !saved && /long\.pdf wasn't saved/.test(toast), [saved, toast]);
  });

  // Closing, then not.
  await part("closing", async () => {
    await go("close.pdf");
    await textBox([500, 420]);
    await type("KEEP ME");
    await ev("T.fail = true; await T.close('close.pdf')");
    check("closing asks about it", (await ev("return T.asks()")).includes("Close without it"), await ev("return T.asks()"));
    await ev("await T.press('Stay open')");
    await ev("T.fail = false");
    await command("Rotate page 180°");
    await ev("T.fail = true; await T.close('close.pdf'); await T.press('Close without it'); await T.w(400)");
    const asked = await ev("return T.asks()");
    check("then asks about the other changes", /Cancel/.test(asked), asked);
    await ev("await T.press('Cancel'); await T.w(300)");
    boxes = await ev("return T.boxes('.an-edit')");
    check("cancelled, the text is still there", boxes.join() === "KEEP ME", boxes);
    saved = await ev("return T.save()");
    check("and it's still in the way of saving", !saved, saved);
    await ev("T.fail = false");
    saved = await ev("return T.save(2500)");
    boxes = await ev("return T.boxes('.an-edit')");
    check("once it can be written, saving takes it in", saved && !boxes.length, [saved, boxes, await ev("return T.toast()")]);
    check("the file has the text", file("close.pdf").includes("KEEP ME"), "");
  });

  // Typing on while it's being written.
  await part("typing on", async () => {
    await go("slow.pdf");
    boxes = await textBox([500, 420]);
    await type("one");
    await ev("T.slow = 1500; T.save(10); await T.w(200)");
    await ev("const b = T.shown('.an-edit')[0]; b?.focus(); await T.w(50)");
    await type(" two");
    boxes = await ev("return T.boxes('.an-edit')");
    await ev("await T.w(3500); T.slow = 0; await T.save(1500)");
    const has = (w) => file("slow.pdf").includes(w);
    check("what's typed while a box is written is kept or not taken", boxes.join() === "one" || has("one two"), [boxes, has("one two")]);
  });

  // A value the form doesn't take.
  await part("a refused value", async () => {
    await go("form.pdf");
    await click(await ev("return T.at('input.fw-text, .fw-text')"));
    await type("not a date");
    await ev("T.refuse = true");
    saved = await ev("return T.save()");
    toast = await ev("return T.toast()");
    check("a refused value: says the file wasn't saved, and why", !saved && /form\.pdf wasn't saved/.test(toast) && /valid value/.test(toast), [saved, toast]);
    await ev("T.refuse = false");
  });

  // A tab moved to a window of its own.
  await part("moving", async () => {
    await go("move.pdf");
    await textBox([500, 420]);
    await type("COME ALONG");
    await ev("T.fail = true; document.activeElement.blur(); await T.w(500)");
    await command("Move tab to new window");
    await wait(1500);
    const tabs = await ev("return T.tabs()");
    boxes = await ev("return T.boxes('.an-edit')");
    check("a tab with text that can't be written doesn't move", tabs.some((t) => t.includes("move.pdf")) && boxes.join() === "COME ALONG", [tabs, boxes]);
    await ev("T.fail = false; document.activeElement.blur(); await T.w(300)");
  });

  // Rotations saved by themselves, while a paragraph is typed.
  await part("rotations", async () => {
    await go("turn.pdf");
    await command("Turn on auto-save for rotations");
    await editText();
    await ev("document.body.dispatchEvent(new KeyboardEvent('keydown', { key: 'r', code: 'KeyR', bubbles: true, cancelable: true })); await T.w(250)");
    const turned = await ev("return T.at('.te-para', 1)");
    await click(turned);
    await ev("T.calls.length = 0");
    await type("STILL ");
    await wait(2200);
    boxes = await ev("return T.boxes('.te-edit')");
    const calls = await ev("return T.calls.join()");
    check("rotations saved by themselves wait until the paragraph is done", boxes.some((t) => t.includes("STILL")) && !/save/.test(calls), [boxes, calls, turned]);
    await ev("document.activeElement.blur(); await T.w(3500)");
    const later = await ev("return T.calls.join()");
    console.log(`(calls after it was done: ${later})`);
  });

  /** A page's words, as the file has them now. */
  const said = (name, page) =>
    ev(`const d = await __TAURI_INTERNALS__.invoke("open_document", { path: T.paths.find((p) => p.endsWith("${name}")) });
        const w = d.pageCount > ${page} ? (await __TAURI_INTERNALS__.invoke("paragraphs", { doc: d.docId, page: ${page} })).map((p) => p.t).join(" ") : "";
        void __TAURI_INTERNALS__.invoke("close_document", { doc: d.docId }); return [d.pageCount, w]`);
  const key = (name, vk, modifiers = 0) => send("Input.dispatchKeyEvent", { type: "keyDown", key: name, code: name.length === 1 ? `Key${name.toUpperCase()}` : name, windowsVirtualKeyCode: vk, modifiers });

  // Rotations are saved by themselves; a page deleted right after one isn't.
  await part("turned then deleted", async () => {
    await go("del.pdf");
    if (only) await command("Turn on auto-save for rotations");
    await ev("T.calls.length = 0");
    await command("Rotate page 180°");
    await command("Delete page");
    await wait(2500);
    const got = [await ev("return T.calls.filter((c) => /^save/.test(c)).join()"), await ev("return T.of('del.pdf')"), (await said("del.pdf", 0))[0], await ev("return T.pages()")];
    check("a page deleted after a rotation isn't saved by itself", got[0] === "" && got[1] === "unsaved" && got[2] === 20 && /19/.test(got[3]), got);
    await command("Undo");
    await wait(2500);
    const back = [await ev("return T.calls.filter((c) => /^save/.test(c)).join()"), await ev("return T.of('del.pdf')"), (await said("del.pdf", 0))[0]];
    check("undone, only the rotation is left, and is saved", back[0] !== "" && back[1] === "saved" && back[2] === 20, back);
  });

  // Changes while the file is written.
  await part("changed while saving", async () => {
    await go("saving.pdf");
    await command("Delete page");
    await ev("T.slowSave = 2500; T.save(10); await T.w(300)");
    await command("Delete page");
    toast = await ev("return T.toast()");
    check("a change while the file is saved is refused, and says so", /being saved/.test(toast), toast);
    await ev("await T.w(3500); T.slowSave = 0");
    const got = [await ev("return T.of('saving.pdf')"), await ev("return T.pages()"), await said("saving.pdf", 0)];
    check("the tab and the file have the same pages", got[0] === "saved" && /19/.test(got[1]) && got[2][0] === 19 && /Page 2\./.test(got[2][1]), got);
    await command("Delete page");
    check("after that it takes changes again", /18/.test(await ev("return T.pages()")), await ev("return T.pages()"));
  });

  /** The text of the comments on a page of the file. */
  const comments = (name, page) =>
    ev(`const d = await __TAURI_INTERNALS__.invoke("open_document", { path: T.paths.find((p) => p.endsWith("${name}")) });
        const a = JSON.parse(await __TAURI_INTERNALS__.invoke("annots", { doc: d.docId, page: ${page} })).filter((a) => a.t === "FreeText").map((a) => a.text).join("|");
        void __TAURI_INTERNALS__.invoke("close_document", { doc: d.docId }); return a`);
  const values = (name) =>
    ev(`const d = await __TAURI_INTERNALS__.invoke("open_document", { path: T.paths.find((p) => p.endsWith("${name}")) });
        await __TAURI_INTERNALS__.invoke("forms_init", { doc: d.docId });
        const w = JSON.parse(await __TAURI_INTERNALS__.invoke("widgets", { doc: d.docId, page: 0 }));
        void __TAURI_INTERNALS__.invoke("close_document", { doc: d.docId }); return Object.fromEntries(w.map((w) => [w.name, w.v]))`);

  // A text box typed while a save takes a page out: it goes on the page it was drawn on.
  await part("a box while saving", async () => {
    await go("boxes.pdf");
    /** Shows the page at `view` (from the top of it). */
    const show = (view) =>
      ev(`const v = T.shown('.viewer')[0], tops = () => [...v.querySelectorAll('.pg')].map((p) => p.getBoundingClientRect().top).sort((a, b) => a - b);
          v.scrollTop = 0; await T.w(400); const t = tops(); v.scrollTop = ${view} * (t[1] - t[0]); await T.w(600); return T.pages()`);
    await command("Delete page");
    await show(1);
    await ev("await T.hold()");
    boxes = await textBox([500, 420]);
    check("a text box opens while the file is saved", boxes.length === 1, [boxes, await ev("return T.toast()")]);
    await type("ON PAGE TWO");
    await ev("document.activeElement.blur(); await T.w(300)");
    boxes = await ev("return T.boxes('.an-edit')");
    check("its text waits for the save", boxes.join() === "ON PAGE TWO", [boxes, await ev("return T.toast()")]);
    await ev("await T.letGo()");
    check("then goes in, and is still to be saved", !(await ev("return T.boxes('.an-edit')")).length && (await ev("return T.of('boxes.pdf')")) === "unsaved", await ev("return [T.boxes('.an-edit'), T.of('boxes.pdf'), T.toast()]"));
    await ev("return T.save(2000)");
    const all = async () => [await comments("boxes.pdf", 0), await comments("boxes.pdf", 1), await comments("boxes.pdf", 2), (await said("boxes.pdf", 1))[1].slice(0, 200)];
    const got = await all();
    check("on the page it was drawn on", got.slice(0, 3).join() === ",ON PAGE TWO," && /Page 3\./.test(got[3]), got);

    // The same comment opened again during another such save, which moves its page to the front.
    await show(0);
    await command("Delete page");
    await show(0);
    await ev("await T.hold()");
    const at = await ev("return T.at('.an-hit')");
    if (!at) return check("the comment can be opened again", false, await ev("return [T.pages(), [...document.querySelectorAll('.an-hit')].map((e) => JSON.stringify(e.getBoundingClientRect())), T.toast()]"));
    for (const n of [1, 2]) {
      await send("Input.dispatchMouseEvent", { type: "mousePressed", x: at[0], y: at[1], button: "left", buttons: 1, clickCount: n });
      await send("Input.dispatchMouseEvent", { type: "mouseReleased", x: at[0], y: at[1], button: "left", buttons: 0, clickCount: n });
    }
    await wait(400);
    await type(" AGAIN");
    // Left being typed in when the save ends.
    await ev("await T.letGo()");
    boxes = await ev("return [T.boxes('.an-edit').join(), document.activeElement?.className]");
    check("a box still typed in stays open after the save", /AGAIN/.test(boxes[0]) && boxes[1] === "an-edit", boxes);
    await ev("return T.save(2500)");
    const again = await all();
    check("the comment is changed, not another made", /ON PAGE TWO/.test(again[0]) && /AGAIN/.test(again[0]) && !again[0].includes("|") && again[1] === "" && again[2] === "", again);
  });

  // A paragraph typed while a save takes a page out.
  await part("a paragraph while saving", async () => {
    await go("paras.pdf");
    await editText();
    await command("Delete page");
    await ev("await T.hold()");
    await click(await ev("return T.at('.te-para', 0)"));
    await type(" TYPED");
    await ev("document.activeElement.blur(); await T.letGo()");
    check("the paragraph goes in after the save", !(await ev("return T.boxes('.te-edit')")).length && (await ev("return T.of('paras.pdf')")) === "unsaved", await ev("return [T.boxes('.te-edit'), T.of('paras.pdf'), T.toast()]"));
    // One more, on the page as the save left it.
    const second = await ev("return T.at('.te-para', 0)");
    if (!second) return check("the page can be edited after the save", false, await ev("return [T.pages(), T.shown('.te-para').map((e) => JSON.stringify(e.getBoundingClientRect())), T.shown('.viewer').map((v) => v.scrollTop)]"));
    await click(second);
    const words = await ev("return T.boxes('.te-edit').join()");
    await type(" SECOND");
    await ev("document.activeElement.blur(); await T.w(800); await T.save(2500)");
    const got = [await said("paras.pdf", 0), await said("paras.pdf", 1), words];
    check("both on the page they were typed on", /TYPED/.test(got[0][1]) && /SECOND/.test(got[0][1]) && /Page 2\./.test(got[0][1]) && !/TYPED|SECOND/.test(got[1][1]), got);
    await ev("await T.press('Tools'); await T.press('Edit')");
  });

  // Form fields typed in while the file is saved.
  await part("fields while saving", async () => {
    const field = (name) => `T.shown('.fw').find((e) => e.title.startsWith("${name}"))`;
    const into = async (name) => click(await ev(`const r = ${field(name)}.getBoundingClientRect(); return [Math.round(r.x + r.width / 2), Math.round(r.y + r.height / 2)]`));
    await go("fields.pdf");
    await into("name");
    await type("First Person");
    await key("Tab", 9);
    await ev("await T.hold()");
    await into("email");
    await type("a@b.in");
    await into("comments");
    await wait(300);
    check("what's typed in a field during a save stays in it", (await ev(`return ${field("email")}.value`)) === "a@b.in", await ev(`return [${field("email")}.value, T.toast()]`));
    await ev("await T.letGo()");
    const now = await ev(`return [${field("name")}.value, ${field("email")}.value, T.of('fields.pdf')]`);
    check("after the save it's in the form, still to be saved", now.join() === "First Person,a@b.in,unsaved", now);
    await ev("return T.save(2500)");
    const got = await values("fields.pdf");
    check("and the next save has it", got.name === "First Person" && got.email === "a@b.in", got);

    // Still typing when the save ends.
    await go("typing.pdf");
    await into("name");
    await type("First Person");
    await key("Tab", 9);
    await ev("await T.hold()");
    await into("email");
    await type("one");
    await ev("await T.letGo()");
    await type("two");
    const on = await ev(`return [${field("email")}.value, document.activeElement === ${field("email")}]`);
    check("typing goes on in the same field when the save ends", on[0] === "onetwo" && on[1], on);
    await ev("return T.save(2500)");
    check("and all of it is saved", (await values("typing.pdf")).email === "onetwo", await values("typing.pdf"));
  });

  // Split: files that weren't asked about are not replaced.
  await part("splitting", async () => {
    await go("split.pdf");
    const at = (n) => path.join(tmp, `split - ${n}.pdf`);
    fs.writeFileSync(at(1), "mine 1");
    fs.writeFileSync(at(3), "mine 3");
    await command("Split");
    await ev("await T.press('Every few pages')");
    const button = "return T.shown('button').map((b) => b.innerText.trim()).filter((t) => /into \\d+ files/.test(t)).join()";
    const first = await ev(button);
    await ev(`await T.press(${JSON.stringify(first)})`);
    const asked = await ev(button);
    check("Split asks before it replaces a file", first === "Split into 2 files" && asked === "Replace and split into 2 files", [first, asked]);
    await command("Insert blank page");
    await wait(600);
    const then = await ev(button);
    await ev(`await T.press(${JSON.stringify(then)}); await T.w(1200)`);
    const left = [then, fs.readFileSync(at(3)).subarray(0, 6).toString(), await ev(button), await ev("return T.shown('.tool-note')[0]?.innerText")];
    check("a file it didn't ask about isn't replaced", left[1] === "mine 3" && /3 files/.test(left[0]), left);
    await ev(`await T.press(${JSON.stringify(left[2])}); await T.w(1500)`);
    check("once asked about, it is", [1, 2, 3].every((n) => fs.existsSync(at(n)) && fs.readFileSync(at(n)).subarray(0, 4).toString() === "%PDF"), [1, 2, 3].map((n) => fs.existsSync(at(n)) && fs.readFileSync(at(n)).subarray(0, 6).toString()));
  });

  // Markdown: a PDF of what's typed, right after typing it.
  await part("markdown", async () => {
    await go("notes.md");
    await command("Edit the Markdown source");
    await wait(800);
    await ev(`T.saveTo = ${JSON.stringify(path.join(tmp, "notes.pdf"))}; const a = T.shown('.md-source')[0]; a.focus(); a.setSelectionRange(0, 0)`);
    await type("JUSTTYPED words here\n\n");
    await ev("document.body.dispatchEvent(new KeyboardEvent('keydown', { key: 's', code: 'KeyS', ctrlKey: true, shiftKey: true, bubbles: true, cancelable: true })); await T.w(3500)");
    const pdf = path.join(tmp, "notes.pdf");
    const words = fs.existsSync(pdf) ? await ev(`T.paths.push(${JSON.stringify(pdf)}); return T.words("notes.pdf")`) : "(no file)";
    const got = [words.slice(0, 120), await ev("return T.of('notes.md')"), file("notes.md").includes("JUSTTYPED")];
    check("the copy as PDF has what was just typed", /JUSTTYPED/.test(got[0]), got);
    check("the tab stays on the .md, unsaved", got[1] === "unsaved" && !got[2], [got, await ev("return T.tabs()")]);
    saved = await ev("return T.save(1500)");
    check("saving then writes the .md", file("notes.md").includes("JUSTTYPED") && (await ev("return T.of('notes.md')")) === "saved", [saved, await ev("return T.toast()")]);
  });

  // Find: the pages shown, and no highlights left from the last search.
  await part("finding", async () => {
    await go("find.pdf");
    const find = async (text) => {
      await ev("document.body.dispatchEvent(new KeyboardEvent('keydown', { key: 'f', code: 'KeyF', ctrlKey: true, bubbles: true, cancelable: true })); await T.w(300); document.querySelector('.findbar input').select()");
      await type(text);
      await wait(1200);
      return ev("return [T.shown('.findbar .count')[0]?.innerText, document.querySelectorAll('.mark-hit').length]");
    };
    const before = await find("jump to each");
    check("find counts every page", /20/.test(before[0]) && before[1] > 0, before);
    const none = await find("jump to nowhere");
    check("a search that finds nothing leaves no highlight", /No matches/.test(none[0]) && none[1] === 0, none);
    await key("Escape", 27);
    await command("Delete page");
    const after = await find("jump to each");
    check("a deleted page isn't counted", /19/.test(after[0]), after);
    await key("Escape", 27);
  });

  // Redact: marks only what's asked for now.
  await part("redacting", async () => {
    await go("redact.pdf");
    await command("Redact: remove or cover");
    const box = "T.shown('input').find((i) => /Word or phrase/.test(i.placeholder))";
    await ev(`${box}.focus()`);
    await type("jump");
    await ev("await T.press('Find'); await T.w(1200)");
    const marks = "return T.shown('button').map((b) => b.innerText.trim()).filter((t) => /^Mark all/.test(t)).join()";
    const first = await ev(marks);
    await ev(`${box}.focus()`);
    await type("ing");
    const then = await ev(marks);
    check("other words take the old matches away", first === "Mark all 20" && then === "", [first, then]);
    // (The pane goes along to the next tab: closed for the parts after this.)
    await ev("await T.press('Tools'); await T.press('Redact')");
    check("Redact closes", !(await ev(`return !!${box}`)), "");
  });

  // Edit text on a signed file asks first.
  await part("signed", async () => {
    if (!files.some((f) => f.endsWith("signed.pdf"))) return console.log("SKIP signed: no dsc_test");
    await go("signed.pdf");
    await ev("await T.press('Tools'); await T.press('Edit'); await T.w(900)");
    const asked = await ev("return document.body.innerText.includes('Change a signed file?')");
    check("Edit text on a signed file asks first", asked && !(await ev("return T.shown('.te-para').length")), asked);
    await ev("await T.press('Cancel'); await T.w(500)");
    check("cancelled, nothing can be edited", !(await ev("return T.shown('.te-para').length")), 0);
    const asks = "return document.body.innerText.includes('Change a signed file?')";
    const edit = "await T.press('Tools'); await T.press('Edit'); await T.w(900)";
    await ev(`${edit}; await T.press('Edit anyway'); await T.w(500)`);
    check("agreed to, it can", (await ev("return T.shown('.te-para').length")) > 0, 0);
    await ev(edit);
    await ev(edit);
    check("and isn't asked again", !(await ev(asks)) && (await ev("return T.shown('.te-para').length")) > 0, await ev(asks));
    await ev(edit);
    // Signed again (the engine's list is made to say so, once the file is saved).
    await ev("T.sigs = { more: [{ i: 1, name: 'Signature2', end: 999999 }] }");
    await command("Rotate page 180°");
    await ev("await T.save(2500)");
    await ev(edit);
    check("with another signature it's asked again", await ev(asks), await ev("return [T.shown('.te-para').length, T.toast(), T.calls.join()]"));
    await ev("await T.press('Cancel'); T.sigs = null");

    // Opened just now: its signatures are still being checked, or can't be.
    for (const [name, how] of [["late.pdf", "{ slow: 4000 }"], ["unchecked.pdf", "{ fail: true }"]]) {
      const p = path.join(tmp, name);
      fs.copyFileSync(files.find((f) => f.endsWith("signed.pdf")), p);
      await ev(`T.sigs = ${how}`);
      spawn(exe, [p], { stdio: "ignore" });
      for (let i = 0; i < 40 && !(await ev(`return !!T.tab('${name}')`)); i++) await wait(100);
      await wait(700);
      await ev(edit);
      const early = await ev("return T.shown('.te-para').length");
      await ev("await T.w(4500)");
      check(`${name}: asked, though the check ${name === "late.pdf" ? "wasn't done" : "failed"}`, !early && (await ev(asks)), [early, await ev(asks), await ev("return T.shown('.te-para').length")]);
      await ev("await T.press('Cancel'); T.sigs = null");
    }
  });

  // Recognized text: a drag along a line selects that line.
  await part("selecting", async () => {
    if (!files.some((f) => f.endsWith("flyer.pdf"))) return console.log("SKIP selecting: no select_test");
    await go("flyer.pdf");
    await ev("navigator.clipboard.writeText = async (t) => void (T.copied = t); document.body.dispatchEvent(new KeyboardEvent('keydown', { key: 'f', code: 'KeyF', ctrlKey: true, bubbles: true, cancelable: true })); await T.w(300)");
    for (const words of ["Cotton Fabrics", "Dyed Poplin", "Printed Voile"]) {
      await ev("document.querySelector('.findbar input')?.focus(); document.querySelector('.findbar input')?.select()");
      await type(words);
      await wait(1200);
      const r = await ev("const r = document.querySelector('.mark-hit')?.getBoundingClientRect(); return r && [r.left, r.top, r.right, r.bottom]");
      if (!r) {
        check(`"${words}" is found on the page`, false, null);
        continue;
      }
      const y = (r[1] + r[3]) / 2;
      await drag([r[0] + 1, y], [r[2] - 1, y]);
      await ev("T.copied = null; document.activeElement?.blur(); document.body.dispatchEvent(new KeyboardEvent('keydown', { key: 'c', code: 'KeyC', ctrlKey: true, bubbles: true, cancelable: true })); await T.w(500)");
      const got = await ev("return T.copied");
      check(`a drag over "${words}" selects it`, got?.trim() === words, [got, r]);
    }
  });

  // The page count goes along to another window. (Last: the tab leaves this one.)
  await part("counted", async () => {
    await go("count.pdf");
    await command("Delete page");
    await command("Move tab to new window");
    await wait(2500);
    const other = await connect((t) => !ws.url.endsWith(t.id)).catch(() => null);
    if (!other) return check("another window opens", false, [await ev("return [T.toast(), T.asks(), T.tabs()]"), await (await fetch(`http://127.0.0.1:${port}/json`)).json()]);
    const shown = await new Promise((r) => {
      other.addEventListener("message", (m) => r(JSON.parse(m.data).result?.result?.value));
      other.send(JSON.stringify({ id: 1, method: "Runtime.evaluate", params: { expression: "document.querySelector('.pagebox')?.innerText.trim()", returnByValue: true } }));
    });
    check("a tab moved to another window has its own page count", /19/.test(shown), shown);
  });
} catch (e) {
  console.error(e);
  failures++;
} finally {
  // Its own process and the ones it started, nothing else.
  try {
    execSync(`taskkill /PID ${app.pid} /T /F`, { stdio: "ignore" });
  } catch {}
  await wait(800);
  putBack();
  if (process.env.KEEP) for (const f of files) fs.copyFileSync(f, path.join(process.env.KEEP, path.basename(f)));
  try {
    fs.rmSync(tmp, { recursive: true, force: true, maxRetries: 5 });
  } catch {}
}
console.log(failures ? `${failures} FAILED` : "ALL PASSED");
process.exit(failures ? 1 : 0);
