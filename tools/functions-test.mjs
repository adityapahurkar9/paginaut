// Goes through the app's functions one by one in the real window (Windows), each on files made for it here, and reads what
// was saved with the mupdf package, not with Paginaut.
//   node tools/functions-test.mjs [path of paginaut.exe]     (a debug build: src-tauri/target/debug/paginaut.exe)
//   ONLY=protect,merge node tools/functions-test.mjs          (some parts only)   KEEP=<folder> keeps the files
// Your settings are set aside meanwhile (app-window.mjs). Your signatures, certificates, fonts, skin and voices are left
// alone: signing is with a certificate made here. Not done here, for what they'd do to the computer: printing on paper,
// setting the default app, downloads (languages, voices, LibreOffice, updates). Sound is muted.
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import zlib from "node:zlib";
import { execFileSync } from "node:child_process";
import * as mupdf from "mupdf";
import { mustNotRun, startApp, wait } from "./app-window.mjs";

const root = path.resolve(import.meta.dirname, "..");
const exe = path.resolve(process.argv[2] ?? path.join(root, "src-tauri/target/debug/paginaut.exe"));
mustNotRun();
const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "paginaut-functions-"));
const at = (name) => path.join(tmp, name);

// ---------------------------------------------------------------- the files

/** A PDF of `pages`, each a list of [text, x, y, size]; `more(doc)` adds to it. */
function pdf(name, pages, more = () => {}) {
  const doc = new mupdf.PDFDocument();
  const fonts = { F1: doc.addSimpleFont(new mupdf.Font("Helvetica")), F2: doc.addSimpleFont(new mupdf.Font("Helvetica-Bold")) };
  for (const p of pages) {
    const text = p.filter(Array.isArray).map(([t, x, y, size = 12, f = "F1"]) => `BT /${f} ${size} Tf ${x} ${y} Td (${t.replace(/[\\()]/g, "\\$&")}) Tj ET`);
    doc.insertPage(-1, doc.addPage([0, 0, 595, 842], 0, { Font: fonts }, [...text, ...p.filter((t) => typeof t === "string")].join("\n")));
  }
  more(doc);
  fs.writeFileSync(at(name), doc.saveToBuffer("compress").asUint8Array());
  return at(name);
}
/** `n` pages with a heading and lines of their own. */
const plain = (name, n, more) =>
  pdf(name, Array.from({ length: n }, (_, i) => [[`Chapter ${i + 1}`, 60, 760, 24, "F2"], ...Array.from({ length: 8 }, (_, l) => [`Page ${i + 1} line ${l + 1} of the sample text for ${name.replace(/\..*/, "")}.`, 60, 720 - l * 18])]), more);
/** A picture (PNG) of `w` by `h` in one colour with a darker half. */
function png(name, w, h, [r, g, b]) {
  const raw = Buffer.alloc((w * 3 + 1) * h);
  for (let y = 0; y < h; y++) for (let x = 0; x < w; x++) raw.set(x < w / 2 ? [r, g, b] : [r >> 1, g >> 1, b >> 1], y * (w * 3 + 1) + 1 + x * 3);
  const chunk = (t, d) => {
    const body = Buffer.concat([Buffer.from(t, "latin1"), d]), out = Buffer.alloc(body.length + 8);
    out.writeUInt32BE(d.length, 0), body.copy(out, 4), out.writeUInt32BE(zlib.crc32(body), body.length + 4);
    return out;
  };
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(w, 0), ihdr.writeUInt32BE(h, 4), ihdr.set([8, 2, 0, 0, 0], 8);
  fs.writeFileSync(at(name), Buffer.concat([Buffer.from("\x89PNG\r\n\x1a\n", "latin1"), chunk("IHDR", ihdr), chunk("IDAT", zlib.deflateSync(raw)), chunk("IEND", Buffer.alloc(0))]));
  return at(name);
}
const text = (name, s) => (fs.writeFileSync(at(name), s), at(name));

// ---------------------------------------------------------------- reading what was made

const read = (file, password) => {
  const doc = mupdf.Document.openDocument(fs.readFileSync(file), "application/pdf");
  if (password !== undefined && !doc.authenticatePassword(password)) throw new Error("wrong password");
  return doc;
};
const pageText = (doc, i) => doc.loadPage(i).toStructuredText().asText();
const pages = (file) => read(file).countPages();
/** The first line of every page: which pages they are. */
const heads = (file) => ((d) => Array.from({ length: d.countPages() }, (_, i) => pageText(d, i).trim().split("\n")[0]))(read(file));
/** What's in a zip file (Word, Excel, PowerPoint, EPUB), by name. */
function unzip(file) {
  const b = fs.readFileSync(file), out = {};
  let end = b.length - 22;
  while (end > 0 && b.readUInt32LE(end) !== 0x06054b50) end--;
  let p = b.readUInt32LE(end + 16);
  for (let i = b.readUInt16LE(end + 10); i--; ) {
    const n = b.readUInt16LE(p + 28), at = b.readUInt32LE(p + 42), size = b.readUInt32LE(p + 20), name = b.toString("utf8", p + 46, p + 46 + n);
    const from = at + 30 + b.readUInt16LE(at + 26) + b.readUInt16LE(at + 28), data = b.subarray(from, from + size);
    out[name] = b.readUInt16LE(p + 10) ? zlib.inflateRawSync(data) : data;
    p += 46 + n + b.readUInt16LE(p + 30) + b.readUInt16LE(p + 32);
  }
  return out;
}

let failures = 0;
const check = (name, ok, got) => {
  console.log(`${ok ? "PASS" : "FAIL"} ${name}${ok ? "" : `: ${String(JSON.stringify(got)).slice(0, 600)}`}`);
  if (!ok) failures++;
};

// Runs in the page: more ways to find and fill what's shown.
const helpers = () => {
  const T = window.T;
  const name = (e) => (e.innerText?.trim() || e.title || e.ariaLabel || "").replace(/\s+/g, " ");
  const inside = (scope) => (e) => !scope || e.closest(scope);
  /** The last button shown whose text (or title) begins with `t`: what's opened last is over the rest. */
  T.button = (t, scope) => {
    const all = T.shown("button,[role=button],[role=menuitem],[role=tab],.menu-item").filter(inside(scope)).filter((e) => !e.disabled);
    return all.filter((e) => name(e) === t).at(-1) ?? all.filter((e) => name(e).startsWith(t) || e.title.startsWith(t)).at(-1);
  };
  T.push = async (t, scope, ms = 400) => {
    const b = T.button(t, scope);
    if (!b) throw new Error(`no button "${t}"${scope ? ` in ${scope}` : ""}: ${T.shown("button").filter(inside(scope)).map(name).slice(-25).join(" | ")}`);
    b.click();
    await T.w(ms);
    return true;
  };
  /** Fills the n-th field of `sel` shown, as typing would. */
  T.fill = async (sel, v, n = 0) => {
    const e = T.shown(sel)[n];
    if (!e) throw new Error(`no field ${sel} ${n}`);
    e.focus();
    if (e.type === "checkbox" || e.type === "radio") e.checked !== v && e.click();
    else {
      Object.getOwnPropertyDescriptor(Object.getPrototypeOf(e), "value").set.call(e, v);
      e.dispatchEvent(new Event("input", { bubbles: true }));
      e.dispatchEvent(new Event("change", { bubbles: true }));
    }
    await T.w(150);
    return true;
  };
  /** The checkbox or radio button whose label begins with `t`. */
  T.tick = async (t, on = true) => {
    const e = T.shown("label").filter((l) => l.innerText.trim().startsWith(t)).at(-1)?.querySelector("input");
    if (!e) throw new Error(`no choice "${t}": ${T.shown("label").map((l) => l.innerText.trim()).join(" | ")}`);
    if (e.checked !== on) e.click();
    await T.w(200);
    return e.checked === on;
  };
  T.until = async (f, ms = 15000) => {
    for (const t = Date.now(); Date.now() - t < ms; await T.w(150)) if (await f()) return true;
    return false;
  };
  // (What's copied is kept here: your clipboard isn't touched.)
  navigator.clipboard.writeText = async (t) => void (T.clip = t);
  navigator.clipboard.write = async (items) => void (T.clip = await (await items[0].getType(items[0].types[0])).arrayBuffer().then((b) => `${items[0].types[0]} ${b.byteLength}`));
  /** Where `x`, `y` (points from the page's top left, 595 wide) of the first page shown is in the window. */
  T.spot = (x, y) => {
    const r = T.shown(".pg-layer").map((e) => e.getBoundingClientRect()).find((r) => r.width > 100 && r.bottom > 150);
    return r && [Math.round(r.x + (x * r.width) / 595), Math.round(r.y + (y * r.width) / 595)];
  };
  T.active = () => document.querySelector(".tab.active,.tab[aria-selected=true],.tab.on")?.innerText.trim() ?? "";
  T.escape = async () => {
    for (let i = 0; i < 3; i++) (document.activeElement ?? document.body).dispatchEvent(new KeyboardEvent("keydown", { key: "Escape", code: "Escape", bubbles: true, cancelable: true })), await T.w(120);
  };
};

let app;
try {
  app = await startApp(exe, [plain("start.pdf", 1)], tmp);
  const { ev, send, click, type, drag, command, gone } = app;
  await ev(`(${helpers})()`);
  const js = JSON.stringify;
  const push = (t, scope, ms) => ev(`return T.push(${js(t)}, ${js(scope)}, ${ms ?? 400})`);
  const fill = (sel, v, n = 0) => ev(`return T.fill(${js(sel)}, ${js(v)}, ${n})`);
  const tick = (t, on = true) => ev(`return T.tick(${js(t)}, ${on})`);
  const toast = () => ev("return T.toast()");
  const saveTo = (name) => (fs.rmSync(at(name), { recursive: true, force: true }), ev(`T.saveTo = ${js(at(name))}`), at(name));
  const pick = (v) => ev(`T.pickTo = ${js(v)}`);
  const key = (k, code, vk, modifiers = 0) => send("Input.dispatchKeyEvent", { type: "keyDown", key: k, code, windowsVirtualKeyCode: vk, modifiers }).then(() => send("Input.dispatchKeyEvent", { type: "keyUp", key: k, code, windowsVirtualKeyCode: vk, modifiers })).then(() => wait(250));
  const CTRL = 2, SHIFT = 8;
  /** Opens files the way the Open command does. */
  const open = async (...files) => {
    await pick(files);
    await command("Open file");
    const last = path.basename(files.at(-1));
    if (!(await ev(`return T.until(() => T.active().includes(${js(last.replace(/\.[^.]+$/, ""))}) && T.shown('.pagebox').length, 40000)`))) throw new Error(`${last} didn't open: ${await toast()}`);
    await wait(500);
  };
  /** Waits for a file that's being written. */
  const made = async (file, ms = 30000) => {
    for (let t = 0, size = -1; t < ms; t += 250, await wait(250)) {
      const now = fs.existsSync(file) ? fs.statSync(file).size : -1;
      if (now > 0 && now === size) return true;
      size = now;
    }
    return false;
  };
  const save = async () => ((await ev("return T.save(300)")), await ev("return T.until(() => !document.querySelector('.tab.active .dot,.tab[aria-selected=true] .dot,.tab.on .dot'), 8000)"), wait(300));
  const saveCopy = async (name) => (await saveTo(name), await command("Save a copy as"), await made(at(name)), at(name));

  const only = process.env.ONLY?.split(",");
  const shots = process.env.SHOT;
  const part = async (name, run) => {
    if (only && !only.includes(name)) return;
    let timer;
    const t = Date.now();
    try {
      await Promise.race([run(), new Promise((_, no) => (timer = setTimeout(() => no(new Error("this part didn't end")), 90000)))]);
    } catch (e) {
      check(name, false, `${e.message ?? e} · toast: ${gone() ? "" : await toast()}`);
      // (Not of the Sign pane: it shows your own signatures.)
      if (shots && !gone() && !(await ev("return T.shown('.signpane .sig-lib, .signpane .lib-del').length || /My signatures/i.test(T.shown('.signpane')[0]?.innerText ?? '')"))) fs.writeFileSync(path.join(shots, `${name}.png`), Buffer.from((await send("Page.captureScreenshot", { format: "png" })).result.data, "base64"));
    }
    clearTimeout(timer);
    if (gone()) throw new Error(gone());
    // Everything closed, nothing saved, for the next part.
    await ev(`T.pickTo = T.saveTo = null; T.calls.length = 0; await T.escape();
      T.shown('.signpane-head button').forEach((b) => b.click()); await T.w(200);
      for (const t of T.tabs().filter((t) => !/start/.test(t))) { await T.close(t.split("\\n")[0]).catch(() => {}); for (const b of ["Don't save", "Don’t save", "Close without it"]) if (T.button(b, ".overlay")) await T.push(b, ".overlay"); }`);
    console.log(`     (${name}: ${((Date.now() - t) / 1000).toFixed(1)} s)`);
  };

  // ---- pages
  await part("turn pages", async () => {
    const f = plain("turn.pdf", 4);
    await open(f);
    await command("Rotate page right");
    await save();
    const rot = (i) => read(f).loadPage(i).getObject().getInheritable("Rotate").asNumber() || 0;
    check("Rotate page right", rot(0) === 90 && rot(1) === 0, [rot(0), rot(1)]);
    // (Saving ends what can be undone.)
    await command("Rotate page left");
    await command("Rotate page 180");
    await command("Undo");
    await saveCopy("turn-undone.pdf");
    check("Rotate page left; Undo of a turn", !read(at("turn-undone.pdf")).loadPage(0).getObject().getInheritable("Rotate").asNumber(), "");
    await command("Rotate page 180");
    await command("Undo");
    await command("Redo");
    await save();
    check("Rotate page 180°; Redo", rot(0) === 180, rot(0));
  });
  await part("delete and blank", async () => {
    const f = plain("delete.pdf", 4);
    await open(f);
    await command("Delete page");
    await save();
    check("Delete page", heads(f).join() === "Chapter 2,Chapter 3,Chapter 4", heads(f));
    await command("Insert blank page");
    await push("Insert", ".overlay", 800).catch(() => {});
    await save();
    check("Insert blank page", heads(f).length === 4 && heads(f).filter((h) => !h).length === 1, heads(f));
  });
  await part("insert from a file", async () => {
    const f = plain("insert.pdf", 3), g = plain("other.pdf", 2);
    await open(f);
    await pick([g]);
    await command("Insert pages from a file");
    await wait(600);
    await push("Insert", undefined, 1200);
    await save();
    check("Insert pages from a file", heads(f).length === 5 && read(f).countPages() === 5 && /other/.test([0, 1, 2, 3, 4].map((i) => pageText(read(f), i)).join()), heads(f));
  });
  await part("merge", async () => {
    const a = plain("merge-a.pdf", 2), b = plain("merge-b.pdf", 1), c = png("merge-c.png", 200, 100, [200, 40, 40]);
    await open(a);
    await command("Merge files into one");
    await pick([b, c]);
    await wait(500);
    await push("Add", undefined, 1200);
    await saveTo("merged.pdf");
    await ev("const b = T.shown('button.pri').at(-1); if (!b) throw new Error('no Merge button'); b.click(); await T.w(1500)");
    await made(at("merged.pdf"));
    const h = heads(at("merged.pdf"));
    check("Merge files (two PDFs and a picture)", h.length === 4 && h[2] === "Chapter 1", h);
  });
  await part("split", async () => {
    const f = plain("split.pdf", 5);
    const dir = at("split-out");
    fs.mkdirSync(dir);
    await open(f);
    await command("Split into files");
    await wait(500);
    await push("Every few pages");
    await ev("const e = T.shown('input[type=number]').at(-1); await T.fill('input[type=number]', '2', T.shown('input[type=number]').indexOf(e))");
    await pick(dir);
    await push("Change");
    await ev("T.shown('button.pri').at(-1).click(); await T.w(2500)");
    const got = fs.readdirSync(dir).sort().map((n) => pages(path.join(dir, n)));
    check("Split every 2 pages", got.join() === "2,2,1", [fs.readdirSync(dir), got]);
  });
  await part("extract", async () => {
    const f = plain("extract.pdf", 4);
    await open(f);
    await saveTo("extracted.pdf");
    await command("Save selected pages");
    await wait(600);
    await ev("if (T.button('Save', '.overlay')) await T.push('Save', '.overlay', 800)");
    check("Save selected pages as a new PDF", (await made(at("extracted.pdf"), 8000)) && heads(at("extracted.pdf")).join() === "Chapter 1", [await toast(), fs.existsSync(at("extracted.pdf")) && heads(at("extracted.pdf"))]);
  });
  await part("crop", async () => {
    const f = plain("crop.pdf", 2);
    await open(f);
    await command("Crop and resize pages");
    await wait(800);
    await push("Fit to content");
    await push("Apply", undefined, 1200);
    await save();
    const b = (i) => read(f).loadPage(i).getBounds();
    const [w, h] = [b(0)[2] - b(0)[0], b(0)[3] - b(0)[1]];
    check("Crop one page to its content", w < 500 && h < 400 && b(1)[2] - b(1)[0] === 595, [b(0), b(1)]);
  });

  // ---- on every page
  await part("page numbers", async () => {
    const f = plain("numbers.pdf", 3);
    await open(f);
    await command("Page numbers, headers and footers");
    await wait(600);
    await push("Page 1 of N");
    await push("Add", undefined, 1500);
    await save();
    check("Page numbers", /Page 1 of 3/.test(pageText(read(f), 0)) && /Page 3 of 3/.test(pageText(read(f), 2)), pageText(read(f), 2));
    await command("Remove page numbers");
    await wait(1200);
    await save();
    check("Remove page numbers", !/Page 1 of 3/.test(pageText(read(f), 0)) && /line 8/.test(pageText(read(f), 0)), pageText(read(f), 0));
  });
  await part("watermark", async () => {
    const f = plain("watermark.pdf", 2);
    await open(f);
    await command("Watermark…");
    await wait(600);
    await fill('input[placeholder^="CONFIDENTIAL"]', "SAMPLE ONLY");
    await push("Add", undefined, 1500);
    await save();
    check("Watermark on every page", [0, 1].every((i) => /SAMPLE ONLY/.test(pageText(read(f), i))), pageText(read(f), 1));
    await command("Remove watermark");
    await wait(1200);
    await save();
    check("Remove watermark", !/SAMPLE ONLY/.test(pageText(read(f), 0)), pageText(read(f), 0));
  });
  await part("page labels", async () => {
    const f = plain("labels.pdf", 4);
    await open(f);
    await command("Page labels");
    await wait(600);
    await fill('select[aria-label="Style"]', await ev("return [...T.shown('select[aria-label=\"Style\"]')[0].options].find((o) => /^i, ii/.test(o.text)).value"));
    await ev("const b = T.shown('button').filter((b) => /^(Apply|Save|OK|Set)/.test(b.innerText.trim())).at(-1); if (!b) throw new Error('no apply button'); b.click(); await T.w(1200)");
    await save();
    check("Page labels", read(f).loadPage(2).getLabel() === "iii", [0, 1, 2, 3].map((i) => read(f).loadPage(i).getLabel()));
  });

  // ---- the document
  await part("properties", async () => {
    const f = plain("properties.pdf", 1);
    await open(f);
    await command("Document properties");
    await wait(600);
    await fill('.overlay input[type="text"], .overlay input:not([type])', "Ledger of tests");
    await fill('.overlay input[type="text"], .overlay input:not([type])', "Test Author", 1);
    await ev("const b = T.shown('.overlay button').filter((b) => /^(Apply|Save|OK)/.test(b.innerText.trim())).at(-1); if (!b) throw new Error('no apply button'); b.click(); await T.w(1000)");
    await save();
    check("Document properties", read(f).getMetaData("info:Title") === "Ledger of tests" && read(f).getMetaData("info:Author") === "Test Author", [read(f).getMetaData("info:Title"), read(f).getMetaData("info:Author")]);
  });
  await part("protect", async () => {
    const f = plain("protect.pdf", 2);
    await open(f);
    await command("Protect with a password");
    await wait(600);
    await tick("Ask for a password").catch(() => fill('.overlay input[type="checkbox"]', true));
    const n = await ev("return T.shown('.overlay input[type=password], .overlay input[type=text]').length");
    for (let i = 0; i < Math.min(n, 2); i++) await fill(".overlay input[type=password], .overlay input[type=text]", "test-4417", i);
    await saveTo("protected.pdf");
    await push("Save a copy", ".overlay", 1500);
    await made(at("protected.pdf"));
    const locked = read(at("protected.pdf"));
    check("Protect with a password", locked.needsPassword() && !locked.authenticatePassword("no") && !!locked.authenticatePassword("test-4417"), [n, locked.needsPassword()]);
    // Opened with it, and taken off again. (The tab went on to the copy: closed first.)
    await command("Close tab");
    await wait(600);
    await pick([at("protected.pdf")]);
    await command("Open file");
    await ev("return T.until(() => T.shown('input[type=password]').length)");
    await fill("input[type=password]", "test-4417");
    await push("Open", ".overlay");
    check("Open a protected file", await ev("return T.until(() => /protected/.test(T.active()) && !T.shown('input[type=password]').length && T.shown('.pagebox').length)"), await toast());
    await wait(500);
    await command("Remove password");
    await wait(700);
    await saveTo("unlocked.pdf");
    await ev("await T.tick('Ask for a password', false).catch(() => {})");
    await ev("const b = T.button('Remove', '.overlay') ?? T.button('Save a copy', '.overlay'); if (!b) throw new Error('no button: ' + T.shown('.overlay')[0]?.innerText); b.click(); await T.w(1500)");
    const open2 = [at("unlocked.pdf"), at("protected.pdf")].find((p) => fs.existsSync(p));
    check("Remove the password", !read(open2).needsPassword() && pages(open2) === 2, [open2, await toast()]);
  });
  await part("read-only", async () => {
    await open(plain("readonly.pdf", 2));
    await saveTo("readonly-out.pdf");
    await command("Make read-only");
    await wait(600);
    await ev("if (T.button('Save', '.overlay')) await T.push('Save', '.overlay')");
    const ok = await made(at("readonly-out.pdf"), 15000);
    const d = ok && read(at("readonly-out.pdf"));
    check("Make read-only", ok && !d.needsPassword() && !d.hasPermission("edit") && d.countPages() === 2, [ok, await toast()]);
  });
  await part("compress", async () => {
    const f = pdf("compress.pdf", [[["Compress me", 60, 700]]], (doc) => {
      const page = doc.loadPage(0).getObject();
      // A big photo-like picture, and an object nothing uses.
      const w = 1600, h = 1200, px = Buffer.alloc(w * h * 3);
      for (let i = 0; i < px.length; i++) px[i] = (i * 7919 + (i >> 8) * 31) & 255;
      const im = doc.addStream(px, { Type: "XObject", Subtype: "Image", Width: w, Height: h, ColorSpace: "DeviceRGB", BitsPerComponent: 8 });
      for (const k of ["Type", "Subtype", "ColorSpace"]) im.put(k, doc.newName({ Type: "XObject", Subtype: "Image", ColorSpace: "DeviceRGB" }[k]));
      page.get("Resources").put("XObject", doc.newDictionary());
      page.get("Resources").get("XObject").put("Im", im);
      page.put("Contents", doc.addStream("BT /F1 12 Tf 60 700 Td (Compress me) Tj ET q 400 0 0 300 60 300 cm /Im Do Q", {}));
    });
    const before = fs.statSync(f).size;
    await open(f);
    await command("Reduce file size");
    await wait(500);
    await ev("T.shown('.overlay input[type=radio]').at(-1).click(); await T.w(200)");
    await push("Save a copy", ".overlay", 300).catch(() => {});
    await saveTo("small.pdf");
    await push("Save a copy", ".overlay", 1500).catch(() => {});
    await made(at("small.pdf"));
    const now = fs.statSync(at("small.pdf")).size;
    check("Reduce file size", now < before / 3 && /Compress me/.test(pageText(read(at("small.pdf")), 0)), [before, now]);
  });
  await part("repair", async () => {
    const f = plain("broken.pdf", 3);
    const b = fs.readFileSync(f);
    fs.writeFileSync(f, b.subarray(0, b.lastIndexOf("startxref") - 40));
    await open(f);
    await command("Repair a damaged");
    await wait(500);
    await saveTo("repaired.pdf");
    await push("Save a copy", ".overlay", 1500);
    check("Repair a damaged PDF", (await made(at("repaired.pdf"))) && /startxref\s+\d+\s+%%EOF\s*$/.test(fs.readFileSync(at("repaired.pdf"), "latin1").slice(-60)) && heads(at("repaired.pdf")).join() === "Chapter 1,Chapter 2,Chapter 3", await toast());
  });
  await part("bookmarks", async () => {
    const f = plain("bookmarks.pdf", 3);
    await open(f);
    await command("Bookmarks from headings");
    await wait(1500);
    await ev("if (T.button('Replace', '.overlay')) await T.push('Replace', '.overlay')");
    await wait(700);
    await save();
    const names = (read(f).loadOutline() ?? []).map((o) => o.title);
    check("Bookmarks from headings", names.join() === "Chapter 1,Chapter 2,Chapter 3", names);
    await command("Add a bookmark for this page");
    await wait(500);
    await type("Mine");
    await key("Enter", "Enter", 13);
    await save();
    const now = (read(f).loadOutline() ?? []).flatMap((o) => [o.title, ...(o.down ?? []).map((d) => d.title)]);
    check("Add a bookmark for this page", now.some((t) => /Mine/.test(t)) && now.length === 4, now);
  });
  await part("attachments", async () => {
    const f = plain("attach.pdf", 1), note = text("note 1.txt", "attached text 4417");
    await open(f);
    await pick([note]);
    await command("Attach a file to the document");
    await wait(1200);
    await save();
    check("Attach a file", Object.keys(read(f).getEmbeddedFiles()).length === 1, Object.keys(read(f).getEmbeddedFiles()));
    await command("Attached files");
    await wait(500);
    await saveTo("note-out.txt");
    await ev("const b = T.shown('button').find((b) => b.title === 'Save…'); if (!b) throw new Error('no Save button'); b.click()");
    check("Save an attached file", (await made(at("note-out.txt"), 8000)) && fs.readFileSync(at("note-out.txt"), "utf8") === "attached text 4417", await toast());
  });
  await part("redact by hand", async () => {
    const f = pdf("redact.pdf", [[["Account 4417 of Asha", 60, 700], ["Mail asha@example.com now", 60, 660]]]);
    await open(f);
    await command("Redact: remove or cover");
    await wait(500);
    await push("Email", ".redactpane", 1500);
    await ev("T.shown('button').find((b) => /^Mark all/.test(b.innerText.trim()))?.click(); await T.w(1000); T.shown('.redact-foot .btn.pri')[0].click(); await T.w(500); [...T.shown('button')].filter((b) => b.innerText.trim() === 'Remove').at(-1).click()");
    await ev("return T.until(() => /Removed what/.test(T.toast()))");
    await save();
    check("Redact what looks like an e-mail address", !/asha@/.test(pageText(read(f), 0)) && !fs.readFileSync(f, "latin1").includes("asha@") && /Account 4417/.test(pageText(read(f), 0)), [pageText(read(f), 0), await toast()]);
  });
  await part("sanitize", async () => {
    const f = plain("sanitize.pdf", 1, (doc) => {
      doc.setMetaData("info:Author", "Secret Author");
      const js = doc.newDictionary();
      js.put("S", doc.newName("JavaScript")), js.put("JS", doc.newString("app.alert(1)"));
      doc.getTrailer().get("Root").put("OpenAction", js);
    });
    await open(f);
    await command("Sanitize: remove");
    await wait(600);
    await push("Sanitize", ".redactpane", 800);
    await ev("if (T.button('Sanitize', '.overlay')) await T.push('Sanitize', '.overlay', 1200)");
    await wait(800);
    await save();
    const raw = read(f);
    check("Sanitize: details and scripts", !raw.getMetaData("info:Author") && raw.getTrailer().get("Root").get("OpenAction").isNull() && !fs.readFileSync(f, "latin1").includes("Secret Author"), [raw.getMetaData("info:Author"), await toast()]);
  });
  await part("pictures", async () => {
    const f = pdf("pictures.pdf", [[["A picture", 60, 700]]]);
    const p = png("green.png", 600, 400, [40, 200, 90]);
    await open(f);
    await pick(p);
    await command("Add a picture to the page");
    await wait(1200);
    const spot = await ev("return T.at('.page')");
    if (spot && !(await ev("return T.of('pictures')")).includes("unsaved")) await click([spot[0] + 200, spot[1] + 100]);
    await wait(800);
    await save();
    const pics = () => { let n = 0; const x = read(f).loadPage(0).getObject().get("Resources").get("XObject"); if (!x.isNull()) x.forEach(() => n++); return n; };
    check("Add a picture to the page", pics() >= 1, [pics(), await toast()]);
    const dir = at("pics-out");
    fs.mkdirSync(dir);
    await ev("await T.escape()");
    await pick(dir);
    await command("Save all pictures");
    await wait(600);
    await push("Choose a folder and save", undefined, 1500);
    const got = fs.readdirSync(dir, { recursive: true }).filter((n) => /\.(png|jpg)$/.test(n));
    check("Save all pictures", got.length === 1, [got, await toast()]);
  });
  await part("table", async () => {
    const rows = [["Item", "Count", "Price"], ["Pens", "12", "40.50"], ["Ink", "3", "99.00"], ["Paper", "7", "250.25"]];
    const lines = ["0.8 w"];
    for (let r = 0; r <= 4; r++) lines.push(`60 ${700 - r * 24} m 420 ${700 - r * 24} l S`);
    for (let c = 0; c <= 3; c++) lines.push(`${60 + c * 120} 700 m ${60 + c * 120} 604 l S`);
    await open(pdf("table.pdf", [[...rows.flatMap((r, y) => r.map((t, x) => [t, 68 + x * 120, 683 - y * 24])), ...lines]]));
    await command("Table on this page");
    await wait(1500);
    const labels = await ev("return T.shown('button').map((b) => b.innerText.trim()).filter(Boolean).slice(-8)");
    await saveTo("table.xlsx");
    await ev("const b = T.shown('button').filter((b) => /Excel/.test(b.innerText)).at(-1); if (!b) throw new Error('no Excel button: ' + T.shown('button').map((b) => b.innerText.trim()).slice(-10)); b.click()");
    await made(at("table.xlsx"));
    const x = unzip(at("table.xlsx")), all = Object.values(x).map(String).join("");
    check("Table to Excel", /Pens/.test(all) && /<v>250\.25<\/v>/.test(all), labels);
    await command("Table on this page");
    await wait(1200);
    await saveTo("table.csv");
    await ev("const b = T.shown('button').filter((b) => /CSV/.test(b.innerText)).at(-1); if (!b) throw new Error('no CSV button'); b.click()");
    check("Table to CSV", (await made(at("table.csv"), 8000)) && /Pens,12,40\.50?/.test(fs.readFileSync(at("table.csv"), "utf8")), fs.existsSync(at("table.csv")) && fs.readFileSync(at("table.csv"), "utf8"));
  });

  // ---- converting
  for (const [label, cmd, ext, good] of [
    ["Word", "Convert to Word", "docx", (f) => /Chapter 1.*Chapter 2/s.test(String(unzip(f)["word/document.xml"]).replace(/<[^>]+>/g, ""))],
    ["PowerPoint", "Convert to PowerPoint", "pptx", (f) => Object.keys(unzip(f)).filter((n) => /slides\/slide\d+\.xml$/.test(n)).length === 2],
    ["Markdown", "Convert to Markdown", "md", (f) => /^#+ .*Chapter 2/m.test(fs.readFileSync(f, "utf8"))],
    ["text", "Convert to text", "txt", (f) => /Page 2 line 8/.test(fs.readFileSync(f, "utf8"))],
  ])
    await part(`to ${label}`, async () => {
      await open(plain(`to-${ext}.pdf`, 2));
      const out = await saveTo(`converted.${ext}`).then?.(() => 0) ?? 0;
      void out;
      await command(cmd);
      await wait(800);
      await push("Convert…", ".convertpane", 1500);
      check(`Convert to ${label}`, (await made(at(`converted.${ext}`), 40000)) && good(at(`converted.${ext}`)), await toast());
    });
  await part("to pictures", async () => {
    await open(plain("to-png.pdf", 2));
    const dir = at("png-out");
    fs.mkdirSync(dir);
    await saveTo("png-out/page.png");
    await pick(dir);
    await command("Convert pages to images");
    await wait(800);
    await push("Convert…", ".convertpane", 3000);
    const got = fs.readdirSync(dir, { recursive: true }).filter((n) => /\.png$/.test(n));
    check("Convert pages to images", got.length === 2, [got, await toast()]);
  });
  await part("to PDF-A", async () => {
    await open(plain("to-pdfa.pdf", 1));
    await saveTo("archive.pdf");
    await command("Convert to Word");
    await wait(600);
    await push("PDF/A", ".convertpane");
    await push("Convert…", ".convertpane", 2500).catch(() => ev("const b = T.shown('.convertpane button').find((b) => /Save|Convert/.test(b.innerText)); b.click()"));
    check("Save as PDF/A", (await made(at("archive.pdf"))) && /pdfaid/.test(read(at("archive.pdf")).getTrailer().get("Root").get("Metadata").readStream().asString()), await toast());
  });

  // ---- other formats open and can become a PDF
  await part("other formats", async () => {
    text("page.svg", '<svg xmlns="http://www.w3.org/2000/svg" width="300" height="200"><rect width="100" height="80" fill="teal"/><text x="20" y="150">Svg words</text></svg>');
    text("words.txt", "Plain words here\n");
    text("notes.md", "# Heading\n\nSome *Markdown* words.\n");
    text("web.html", "<h1>Web heading</h1><p>Web words</p>");
    text("tale.fb2", '<?xml version="1.0"?><FictionBook xmlns="http://www.gribuser.ru/xml/fictionbook/2.0"><description><title-info><book-title>Tale</book-title></title-info></description><body><section><title><p>One</p></title><p>Fiction words</p></section></body></FictionBook>');
    png("photo.png", 64, 48, [10, 120, 220]);
    fs.copyFileSync(path.join(root, "testfiles/book.epub"), at("book.epub"));
    fs.copyFileSync(path.join(root, "testfiles/comic.cbz"), at("comic.cbz"));
    for (const n of ["page.svg", "words.txt", "notes.md", "web.html", "tale.fb2", "photo.png", "book.epub", "comic.cbz"]) {
      await open(at(n)).then(() => check(`Open ${n}`, true), (e) => check(`Open ${n}`, false, String(e)));
      const out = await saveCopy(`${n}.pdf`);
      check(`Save ${n} as a PDF`, fs.existsSync(out) && pages(out) >= 1, await toast());
    }
  });

  // ---- reading and viewing
  const spot = (x, y) => ev(`return T.spot(${x}, ${y})`);
  const menuAt = async ([x, y]) => {
    for (const type of ["mousePressed", "mouseReleased"]) await send("Input.dispatchMouseEvent", { type, x, y, button: "right", buttons: 2, clickCount: 1 });
    await wait(500);
  };
  await part("zoom and go to", async () => {
    await open(plain("view.pdf", 12));
    const zoom = () => ev("return T.shown('button').map((b) => b.innerText.trim()).find((t) => /^\\d+%$/.test(t))");
    await command("Actual size");
    const actual = await zoom();
    await command("Zoom in");
    const more = await zoom();
    await command("Zoom out");
    await command("Zoom out");
    const less = await zoom();
    check("Actual size, Zoom in, Zoom out", actual === "100%" && parseInt(more) > 100 && parseInt(less) < 100, [actual, more, less]);
    await command("Fit page");
    const page = parseInt(await zoom());
    await command("Fit width");
    const width = parseInt(await zoom());
    await command("Reading width");
    const reading = parseInt(await zoom());
    check("Fit page, Fit width, Reading width", page < width && reading <= width && reading >= page, [page, width, reading]);
    await command("Go to page");
    await fill("#page-input", "9");
    await ev("document.getElementById('page-input').dispatchEvent(new KeyboardEvent('keydown', { key: 'Enter', bubbles: true })); await T.w(700)");
    check("Go to page", (await ev("return document.getElementById('page-input').value")) === "9", await ev("return document.getElementById('page-input').value"));
    await command("Double page (two");
    await wait(600);
    const two = await ev("return new Set(T.shown('.pg-layer').map((e) => Math.round(e.getBoundingClientRect().x))).size");
    await command("Single page");
    await wait(600);
    const one = await ev("return new Set(T.shown('.pg-layer').map((e) => Math.round(e.getBoundingClientRect().x))).size");
    check("Double page, Single page", two === 2 && one === 1, [two, one]);
  });
  await part("look", async () => {
    await open(plain("look.pdf", 2));
    await command("Dark pages");
    const night = await ev("return !!document.querySelector('.tabhost.night')");
    await command("Dark pages");
    check("Dark pages", night && !(await ev("return !!document.querySelector('.tabhost.night')")), night);
    const back = () => ev("return getComputedStyle(document.body).backgroundColor + getComputedStyle(document.documentElement).backgroundColor");
    const a = await back();
    await command("Toggle light / dark theme");
    const b = await back();
    await command("Toggle light / dark theme");
    check("Light and dark theme", a !== b && (await back()) === a, [a, b]);
    const side = () => ev("await T.w(500); return document.querySelector('.pg-layer').getBoundingClientRect().x");
    const was = await side();
    await command("Toggle sidebar");
    const now = await side();
    await command("Toggle sidebar");
    check("Sidebar", was !== now && (await side()) === was, [was, now]);
    const rail = () => ev("return T.shown('button').some((b) => b.innerText.trim() === 'Organize')");
    const r = await rail();
    await command("Side bar: show");
    const r2 = await rail();
    await command("Side bar: show");
    check("Side bar on the right", r !== r2 && (await rail()) === r, [r, r2]);
    const size = await ev("return innerHeight");
    await command("Full screen");
    await wait(900);
    const full = await ev("return [innerHeight, screen.height]");
    await command("Full screen");
    await wait(900);
    check("Full screen and back", full[0] === full[1] && (await ev("return innerHeight")) === size, [size, full]);
  });
  await part("read and book", async () => {
    await open(plain("reading.pdf", 5));
    await command("Read mode");
    await wait(1200);
    const t = await ev("return T.shown('.rf')[0]?.innerText ?? ''");
    check("Read mode: the text, with its titles", /Chapter 1/.test(t) && /Page 5 line 8/.test(t) && /Chapter 5/.test(t), t.slice(0, 200));
    await command("Book mode");
    await wait(1500);
    const b = await ev("return T.shown('[class*=rf]').map((e) => e.innerText).join(' ')");
    check("Book mode", /Chapter 1/.test(b), b.slice(0, 200));
    await command("Single page");
    await wait(900);
    check("Back to the pages", await ev("return T.shown('.pg-layer').length > 0"), "");
    await ev("T.calls.length = 0");
    await command("Read aloud");
    const spoke = await ev("return T.until(() => T.calls.includes('tts_speak') && T.shown('.speechbar').length, 8000)");
    await command("Read aloud");
    check("Read aloud, and stop", spoke && (await ev("return T.until(() => !T.shown('.speechbar').length, 4000)")), await toast());
  });
  await part("find and copy", async () => {
    await open(plain("search.pdf", 3));
    await command("Find in document");
    await type("line 7");
    await wait(1200);
    const n = await ev("return T.shown('.pagebox, [class*=find], [class*=search]').map((e) => e.innerText).join(' ')");
    check("Find in document", /\b(1 ?(\/|of) ?)?3\b/.test(n), n.slice(0, 300));
    await ev("await T.escape()");
    const [a, b] = [await spot(62, 118), await spot(380, 118)];
    await drag(a, b);
    await command("Copy selected text");
    const got = await ev("return T.clip");
    check("Select text and copy it", /Page 1 line 1 of the sample/.test(got ?? ""), [got, a, b]);
  });
  await part("area", async () => {
    await open(plain("area.pdf", 1));
    for (const [label, name, good] of [["Save as PDF", "area-out.pdf", (f) => /line 1/.test(pageText(read(f), 0)) && read(f).loadPage(0).getBounds()[2] < 400], ["Save as SVG", "area-out.svg", (f) => /<svg/.test(fs.readFileSync(f, "utf8"))], ["Save as PNG · 150", "area-out.png", (f) => fs.readFileSync(f).readUInt32BE(16) > 400]]) {
      await command("Select an area");
      await wait(400);
      await drag(await spot(50, 60), await spot(350, 200));
      await saveTo(name);
      await push(label, undefined, 500);
      check(`Area: ${label}`, (await made(at(name), 8000)) && good(at(name)), await toast());
    }
    await command("Select an area");
    await wait(400);
    await drag(await spot(50, 60), await spot(350, 200));
    await push("Copy text", undefined, 900);
    check("Area: Copy text", await ev("return /^text\\/plain \\d{2,}/.test(T.clip ?? '')"), await ev("return T.clip"));
  });

  // ---- comments
  await part("comments", async () => {
    const f = plain("comments.pdf", 1);
    await open(f);
    await command("Fit page");
    await ev("await T.push('Comment', '.ribbon')");
    const pull = async (tool, a, b) => {
      await push(tool, undefined, 250);
      await drag(await spot(...a), await spot(...b));
      await wait(300);
      await ev("await T.escape()");
    };
    await pull("Highlight text", [62, 118], [300, 118]);
    await pull("Underline text", [62, 136], [300, 136]);
    await pull("Strike through text", [62, 154], [300, 154]);
    await pull("Highlight an area", [320, 300], [400, 340]);
    await pull("Draw freehand", [60, 320], [160, 360]);
    await pull("Rectangle", [180, 300], [300, 360]);
    await pull("Ellipse", [180, 400], [300, 460]);
    await pull("Line", [60, 400], [160, 440]);
    await pull("Arrow", [60, 450], [160, 480]);
    await push("Add a sticky note", undefined, 250);
    await click(await spot(450, 320));
    await ev("await T.escape()");
    await push("Add a text box", undefined, 250);
    await click(await spot(330, 420));
    await wait(300);
    await type("Box words");
    await ev("document.activeElement.blur(); await T.w(600)");
    await push("Stamp", undefined, 400);
    await push("Approved", undefined, 300);
    await click(await spot(450, 500));
    await wait(600);
    await save();
    const kinds = read(f).loadPage(0).getAnnotations().map((a) => a.getType()).sort();
    const want = ["Circle", "FreeText", "Highlight", "Ink", "Line", "Line", "Square", "StrikeOut", "Stamp", "Text", "Underline"];
    check("Every comment tool", want.every((k) => kinds.filter((x) => x === k).length >= want.filter((x) => x === k).length) && kinds.length === 12, kinds);
    // Undone after deleting one.
    await ev("await T.push('Comments')");
    const list = await ev("return T.shown('.sidebar, [class*=side]').map((e) => e.innerText).join(' ')");
    check("The list of comments", /Box words/.test(list), list.slice(0, 400));
    await command("Make read-only").catch(() => {});
    await saveTo("comments-flat.pdf");
    await ev("await T.escape()");
    await command("Make read-only");
    await made(at("comments-flat.pdf"), 8000);
    check("Comments made part of the page", !read(at("comments-flat.pdf")).loadPage(0).getAnnotations().length && /Box words/.test(pageText(read(at("comments-flat.pdf")), 0)), "");
  });
  await part("edit text", async () => {
    const f = plain("edit.pdf", 1);
    await open(f);
    await command("Edit text and pictures");
    await wait(1200);
    await click(await spot(100, 74));
    await key("a", "KeyA", 65, CTRL);
    await type("Changed title");
    await key("Enter", "Enter", 13, CTRL);
    await wait(900);
    await save();
    const t = pageText(read(f), 0);
    check("Edit text: a longer title stays on its line", /Changed title/.test(t) && !/Chapter 1/.test(t) && /line 8/.test(t), t.slice(0, 200));
    await command("Edit text and pictures");
  });

  // ---- forms
  await part("form", async () => {
    fs.copyFileSync(path.join(root, "testfiles/form.pdf"), at("form.pdf"));
    await open(at("form.pdf"));
    await wait(800);
    const set = async (title, v) => (await click(await ev(`const e = T.shown('.fw').find((e) => (e.title || e.ariaLabel || '').startsWith(${js(title)})); e.scrollIntoView({ block: 'center' }); await T.w(200); const r = e.getBoundingClientRect(); return [Math.round(r.x + r.width / 2), Math.round(r.y + r.height / 2)]`)), v !== undefined && (await type(v)), await ev("document.activeElement.blur(); await T.w(400)"));
    await set("name", "Asha Rao");
    await set("qty", "3");
    await set("price", "20.5");
    await ev("T.shown('.fw-checkbox')[0].click(); await T.w(400); T.shown('.fw-radio')[1].click(); await T.w(400)");
    await save();
    const vals = () => Object.fromEntries(read(at("form.pdf")).loadPage(0).getWidgets().map((w) => [w.getName(), w.getValue()]));
    const v = vals();
    check("Fill a form (text, sum, tick, choice)", v.name === "Asha Rao" && /61\.50?$/.test(v.total) && v.agree === "Yes" && Object.values(v).includes("Female"), v);
    await saveTo("form-flat.pdf");
    await command("Save a flattened copy");
    const flat = (await made(at("form-flat.pdf"), 8000)) && read(at("form-flat.pdf"));
    check("Save a flattened copy of the form", flat && !flat.loadPage(0).getWidgets().length && /Asha Rao/.test(pageText(flat, 0)), await toast());
    const lit = () => ev("return !!document.querySelector('.tabhost.fields-hl')");
    const on = await lit();
    await command(on ? "Hide form field" : "Highlight form fields");
    check("Highlight form fields", (await lit()) !== on, on);
    await command("Clear form");
    await wait(500);
    await ev("if (T.shown('.overlay').length) T.shown('.overlay button.pri, .overlay .btn').at(-1).click(); await T.w(600)");
    await save();
    check("Clear form", !vals().name && !/61/.test(vals().total ?? ""), vals());
  });

  // ---- signing
  await part("fill and sign", async () => {
    const f = plain("fillsign.pdf", 1);
    await open(f);
    await command("Sign pane");
    await wait(800);
    const before = await ev("return T.shown('.signpane img, .signpane canvas').length");
    // (The first New is for signatures, the second for initials.)
    await ev("T.shown('.signpane button').find((b) => b.innerText.trim() === 'New').click(); await T.w(600)");
    await push("Type", ".signpane", 400);
    await fill('.signpane input[placeholder="Your name"]', "Test Signer");
    await ev("T.shown('.signpane .btn.pri').find((b) => !b.disabled && /^(Save|Use|Add|Keep|Done|OK)/.test(b.innerText.trim())).click(); await T.w(1200)");
    const after = await ev("return T.shown('.signpane img, .signpane canvas').length");
    await click(await spot(200, 400));
    await wait(700);
    for (const [i, t] of ["Tick", "Cross", "Dot", "Date"].entries()) {
      await push(t, ".signpane", 300);
      await click(await spot(100 + i * 90, 500));
      await wait(400);
    }
    await save();
    const kinds = read(f).loadPage(0).getAnnotations().map((a) => a.getType());
    check("Make a signature by typing and place it", after === before + 1 && kinds.includes("Stamp"), [before, after, kinds]);
    check("Tick, cross, dot and date", kinds.filter((k) => k !== "Stamp").length === 4, kinds);
    await saveTo("signed-flat.pdf");
    await push("Save locked copy", ".signpane", 800);
    check("Save a locked copy", (await made(at("signed-flat.pdf"), 8000)) && !read(at("signed-flat.pdf")).loadPage(0).getAnnotations().length, await toast());
  });
  await part("certificate", async () => {
    const f = plain("contract.pdf", 1);
    const run = (...a) => execFileSync("openssl", a, { cwd: tmp, stdio: "ignore", env: { ...process.env, MSYS_NO_PATHCONV: "1" } });
    try {
      run("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", "k.pem", "-out", "c.pem", "-subj", "/CN=Paginaut Test Signer", "-days", "30", "-addext", "keyUsage=digitalSignature,nonRepudiation");
      run("pkcs12", "-export", "-inkey", "k.pem", "-in", "c.pem", "-out", "test.pfx", "-passout", "pass:test-4417");
    } catch (e) {
      return console.log(`SKIP certificate: no openssl (${e.message.split("\n")[0]})`);
    }
    await open(f);
    await command("Sign pane");
    await wait(800);
    await pick(at("test.pfx"));
    await push("Use a certificate file", ".signpane", 600);
    await fill(".signpane input[type=password]", "test-4417");
    await push("Open", ".signpane", 1200);
    await tick("Add a trusted timestamp", false);
    await push("Invisible", ".signpane");
    await push("Save as new file", ".signpane");
    await saveTo("contract-signed.pdf");
    const label = await ev("const b = T.shown('.signpane .btn.pri').filter((b) => /^Sign/.test(b.innerText.trim())).at(-1); b.click(); await T.w(1500); return b.innerText");
    const ok = await made(at("contract-signed.pdf"));
    await wait(1500);
    const said = await ev("return T.shown('.signpane')[0]?.innerText ?? ''");
    check("Sign with a certificate file", ok && /\/ByteRange/.test(fs.readFileSync(at("contract-signed.pdf"), "latin1")) && /Paginaut Test Signer/.test(said), [label, await toast(), said.slice(-400)]);
    check("The signature is checked", /hasn.t been altered since it was signed/.test(said), said.slice(-400));
  });

  // ---- text recognition
  await part("OCR", async () => {
    const src = plain("ocr-src.pdf", 1);
    const pix = read(src).loadPage(0).toPixmap([2.5, 0, 0, 2.5, 0, 0], mupdf.ColorSpace.DeviceRGB, false);
    fs.writeFileSync(at("scan-page.png"), pix.asPNG());
    const doc = new mupdf.PDFDocument();
    const im = doc.addImage(new mupdf.Image(fs.readFileSync(at("scan-page.png"))));
    doc.insertPage(-1, doc.addPage([0, 0, 595, 842], 0, { XObject: { Im: im } }, "q 595 0 0 842 0 0 cm /Im Do Q"));
    fs.writeFileSync(at("scanned.pdf"), doc.saveToBuffer("compress").asUint8Array());
    await open(at("scanned.pdf"));
    await command("Recognize text (OCR)");
    await wait(1000);
    await push("Recognize", undefined, 1500);
    await ev("return T.until(() => T.of('scanned') === 'unsaved', 40000)");
    await wait(500);
    await save();
    const t = pageText(read(at("scanned.pdf")), 0);
    check("Recognize text", /Chapter 1/.test(t) && /line 8 of the sample/.test(t), [t.slice(0, 200), await toast()]);
    await command("Remove recognized text");
    await wait(900);
    await ev("if (T.shown('.overlay').length) T.shown('.overlay .btn.pri').at(-1).click(); await T.w(900)");
    await save();
    check("Remove recognized text", !/line 8/.test(pageText(read(at("scanned.pdf")), 0)), await toast());
  });

  // ---- comparing, Office files, web pages, pictures
  await part("compare", async () => {
    const a = pdf("old.pdf", [[["Rent is 5000 a month from June", 60, 600], ["Signed in Pune", 60, 560]]]), b = pdf("new.pdf", [[["Rent is 6500 a month from June", 60, 600], ["Signed in Pune", 60, 560]]]);
    await command("Compare files");
    await wait(500);
    await pick(a);
    await ev("T.shown('.cmp-dialog .btn').filter((b) => /Choose/.test(b.innerText))[0].click(); await T.w(500)");
    await pick(b);
    await ev("T.shown('.cmp-dialog .btn').filter((b) => /Choose/.test(b.innerText)).at(-1).click(); await T.w(500)");
    await push("Compare", ".cmp-dialog", 500);
    await ev("return T.until(() => /6500/.test(T.shown('.cmp-list')[0]?.innerText ?? ''), 15000)");
    const list = await ev("return T.shown('.cmp-list')[0]?.innerText ?? ''");
    check("Compare two PDFs", /5000/.test(list) && /6500/.test(list) && !/Pune/.test(list), list);
    await ev("await T.push('Close the comparison')");
  });
  await part("files to PDF", async () => {
    // (The Word file is one the app makes itself: Convert to Word above, or the sample.)
    const word = path.join(root, "testfiles/office/letter.docx");
    const files = [text("page.html", "<h1>Invoice 4417</h1><table><tr><td>Pens</td><td>12</td></tr></table>")];
    if (fs.existsSync(word)) fs.copyFileSync(word, at("letter.docx")), files.push(at("letter.docx"));
    await pick(files);
    await command("Convert Office files");
    await wait(900);
    await push("Convert ", ".convertpane", 1000);
    await ev("return T.until(() => !/Converting|Waiting/.test(T.shown('.convertpane')[0]?.innerText ?? ''), 60000)");
    const out = files.map((f) => f.replace(/\.\w+$/, ".pdf"));
    check("Web page to PDF", fs.existsSync(out[0]) && /Invoice 4417/.test(pageText(read(out[0]), 0)), await ev("return T.shown('.convertpane')[0]?.innerText"));
    if (out[1]) check("Word file to PDF", fs.existsSync(out[1]) && pageText(read(out[1]), 0).trim().length > 50, await ev("return T.shown('.convertpane')[0]?.innerText"));
    await push("Clear", ".convertpane").catch(() => {});
  });
  await part("pictures to one PDF", async () => {
    await pick([png("one.png", 300, 200, [250, 10, 10]), png("two.png", 200, 300, [10, 10, 250])]);
    await command("Convert images to one PDF");
    await wait(900);
    await saveTo("album.pdf");
    await ev("const b = T.shown('button.pri').at(-1); if (!b) throw new Error('no button'); b.click()");
    check("Convert images to one PDF", (await made(at("album.pdf"), 10000)) && pages(at("album.pdf")) === 2, await toast());
  });
  await part("office files", async () => {
    for (const n of ["report.docx", "budget.xlsx", "deck.pptx"]) {
      const src = path.join(root, "testfiles/office", n);
      if (!fs.existsSync(src)) { console.log(`SKIP ${n}: not in testfiles/office`); continue; }
      fs.copyFileSync(src, at(n));
      await open(at(n));
      const out = await saveCopy(`${n}.pdf`);
      check(`Open ${n} and save it as a PDF`, fs.existsSync(out) && pageText(read(out), 0).trim().length > 20, await toast());
    }
  });
  await part("markdown source", async () => {
    const f = text("edit.md", "# Old heading\n\nWords.\n");
    await open(f);
    await command("Edit the Markdown source");
    await wait(900);
    await fill(".mdpane textarea", "# New heading\n\nWords.\n\n- a list\n");
    await wait(1200);
    const shown = await ev("return T.shown('.tabhost').map((e) => e.innerText).join(' ')");
    await push("Save", ".mdpane", 1000);
    check("Edit the Markdown source", /# New heading\r?\n/.test(fs.readFileSync(f, "utf8")), [fs.readFileSync(f, "utf8"), shown.slice(0, 100)]);
  });

  // ---- more ways
  await part("split other ways", async () => {
    const f = plain("parts.pdf", 6, (doc) => {
      const it = doc.outlineIterator();
      for (const [t, p] of [["First", 0], ["Second", 2], ["Third", 5]]) it.insert({ title: t, uri: `#page=${p + 1}` });
    });
    await open(f);
    for (const [how, fillIn, want] of [["By page ranges", "1-2, 3-6", "2,4"], ["By bookmarks", "", "2,3,1"], ["By file size", "50", "6"]]) {
      const dir = at(how.replaceAll(" ", "-"));
      fs.mkdirSync(dir);
      await command("Split into files");
      await wait(500);
      await push(how);
      if (how === "By page ranges") await ev(`await T.fill('input[placeholder^="One range"]', ${js(fillIn)})`);
      await pick(dir);
      await push("Change");
      await ev("await T.w(400); T.shown('button.pri').at(-1).click(); await T.w(2000)");
      const got = fs.readdirSync(dir).sort((x, y) => x.localeCompare(y, undefined, { numeric: true })).map((n) => pages(path.join(dir, n)));
      check(`Split ${how.toLowerCase()}`, got.join() === want, [fs.readdirSync(dir), got, await toast()]);
      await ev("await T.escape()");
    }
  });
  await part("headers and Bates", async () => {
    const f = plain("bates.pdf", 3);
    await open(f);
    await command("Page numbers, headers");
    await wait(600);
    await push("Bates");
    await ev("const l = T.shown('label').find((l) => l.innerText.trim() === 'Header left'); const i = l.querySelector('input') ?? l.parentElement.querySelector('input'); await T.fill('input', 'Case file', T.shown('input').indexOf(i))");
    await push("Add", undefined, 1500);
    await save();
    const t = [0, 1, 2].map((i) => pageText(read(f), i));
    check("Header text and Bates numbers", t.every((x) => /Case file/.test(x)) && new Set(t.map((x) => x.match(/\b0+(\d)\b/)?.[1])).size === 3, t[1]);
  });
  await part("restrict printing", async () => {
    await open(plain("restrict.pdf", 1));
    await command("Protect with a password");
    await wait(600);
    await tick("Restrict printing and changes");
    await tick("Printing", false);
    await tick("Copying text", false);
    const n = await ev("return T.shown('.overlay input[type=password]').length");
    for (let i = 0; i < n; i++) await fill(".overlay input[type=password]", "owner-4417", i);
    await saveTo("restricted.pdf");
    await push("Save a copy", ".overlay", 1500);
    await made(at("restricted.pdf"));
    const d = read(at("restricted.pdf"));
    check("Restrict printing and copying", !d.needsPassword() && !d.hasPermission("print") && !d.hasPermission("copy") && d.hasPermission("annotate"), [n, ["print", "copy", "annotate", "edit"].map((p) => d.hasPermission(p))]);
  });
  await part("picture menu", async () => {
    // A picture that is on the page already, from its menu (right click).
    const doc = new mupdf.PDFDocument();
    const im = doc.addImage(new mupdf.Image(fs.readFileSync(png("photo2.png", 400, 300, [220, 120, 20]))));
    doc.insertPage(-1, doc.addPage([0, 0, 595, 842], 0, { XObject: { Im: im } }, "q 300 0 0 225 100 500 cm /Im Do Q"));
    fs.writeFileSync(at("withpic.pdf"), doc.saveToBuffer("").asUint8Array());
    await open(at("withpic.pdf"));
    await wait(700);
    for (const [item, name, good] of [["Save picture (PNG", "pic-out.png", (f) => fs.readFileSync(f).readUInt32BE(16) === 400], ["Save picture as PDF", "pic-out.pdf", (f) => pages(f) === 1]]) {
      await saveTo(name);
      await menuAt(await spot(250, 230));
      await push(item, undefined, 600);
      check(`Picture menu: ${item}`, (await made(at(name), 8000)) && good(at(name)), await toast());
    }
    await menuAt(await spot(250, 230));
    await push("Copy picture", undefined, 1000);
    check("Picture menu: Copy picture", await ev("return /^image\\/png \\d{3,}/.test(T.clip ?? '')"), await ev("return T.clip"));
    // Taken off the page by Edit.
    await command("Edit text and pictures");
    await wait(900);
    await click(await spot(250, 230));
    await key("Delete", "Delete", 46);
    await wait(700);
    await save();
    let left = 0;
    read(at("withpic.pdf")).loadPage(0).toPixmap([0.2, 0, 0, 0.2, 0, 0], mupdf.ColorSpace.DeviceGray, false).getPixels().forEach((v) => (left += v < 250));
    check("Edit: delete a picture", left === 0, [left, await toast()]);
    await command("Edit text and pictures");
  });
  await part("page grid", async () => {
    const f = plain("grid.pdf", 4);
    await open(f);
    await command("Page grid");
    await wait(900);
    await ev("T.shown('.grid-body .thumb')[2].click(); await T.w(300)");
    await push("Delete", ".grid-bar, .grid-bar *", 500).catch(() => ev("[...document.querySelectorAll('.grid-bar [aria-label=Delete]')].at(-1).click(); await T.w(500)"));
    // The last page dragged to the front.
    const box = (i) => ev(`const r = T.shown('.grid-body .thumb')[${i}].getBoundingClientRect(); return [Math.round(r.x + r.width / 2), Math.round(r.y + r.height / 2), Math.round(r.x)]`);
    const [a, b] = [await box(2), await box(0)];
    await drag([a[0], a[1]], [b[2] + 4, b[1]]);
    await command("Page grid");
    await save();
    check("Page grid: delete a page, move another", heads(f).join() === "Chapter 4,Chapter 1,Chapter 2", heads(f));
  });
  await part("reading layout", async () => {
    await open(plain("layout.pdf", 1));
    await command("Fix reading layout");
    await wait(1000);
    const boxes = await ev("return T.shown('.lay-box').length");
    await push("Leave out");
    await drag(await spot(50, 50), await spot(250, 95));
    await wait(500);
    await push("Done", undefined, 1200);
    // (It goes back to the way the file was read in, or on to Read mode.)
    if (!(await ev("return T.shown('.rf').length"))) await command("Read mode");
    await ev("return T.until(() => /line 8/.test(T.shown('.rf')[0]?.innerText ?? ''), 5000)");
    const t = await ev("return T.shown('.rf')[0]?.innerText ?? ''");
    check("Fix reading layout: leave out a title", boxes > 0 && /line 8/.test(t) && !/Chapter 1/.test(t), [boxes, t.slice(0, 200)]);
    await command("Single page");
  });
  await part("PDF-A check", async () => {
    await open(plain("check.pdf", 1));
    await command("Document properties");
    await wait(600);
    await push("Check for PDF/A", ".overlay", 1500);
    const t = await ev("return document.body.innerText");
    check("Check for PDF/A", /(isn.t|not) (a )?PDF\/A|font/i.test(t), t.slice(-500));
    await ev("await T.escape()");
  });
  await part("looks of your own", async () => {
    // (Where the app keeps a skin's photo and added fonts: yours, if you have any, are never touched.)
    const data = path.join(process.env.LOCALAPPDATA, "app.paginaut.reader");
    const all = () => ["skin", "fonts"].flatMap((d) => (fs.existsSync(path.join(data, d)) ? fs.readdirSync(path.join(data, d)) : []));
    if (all().length) return console.log("SKIP looks of your own: you have a skin or fonts of your own");
    await command("Settings…");
    await wait(500);
    await push("Themes", ".overlay", 500);
    const colour = () => ev("return getComputedStyle(document.documentElement).getPropertyValue('--bg') + getComputedStyle(document.documentElement).getPropertyValue('--acc')");
    const was = await colour();
    await push("Aa Bb Aa Nord", ".overlay", 700);
    const nord = await colour();
    await push("Aa Bb Aa Standard", ".overlay", 700);
    check("Choose a theme", nord !== was && (await colour()) === was, [was, nord]);
    await pick(png("wall.png", 800, 600, [90, 60, 160]));
    await ev("const b = T.shown('.overlay button').find((b) => b.innerText.trim() === 'Choose a photo…'); if (!b) throw new Error('no picture button: ' + T.shown('.overlay button').map((b) => b.innerText.trim()).slice(-12).join(' | ')); b.click(); await T.w(2000)");
    const has = all().length === 1;
    await ev("const b = T.shown('.overlay button').find((b) => b.innerText.trim() === 'No skin'); if (!b) throw new Error('no way to take the skin off: ' + T.toast()); b.click(); await T.w(1000)");
    check("A picture behind the window, and removing it", has && !all().length, [has, all()]);
    // A font added for headings, and taken away again.
    const font = path.join(process.env.WINDIR, "Fonts/GARA.TTF"), other = path.join(process.env.WINDIR, "Fonts/consola.ttf");
    const had = fs.existsSync(path.join(data, "fonts"));
    const added = await ev(`return __TAURI_INTERNALS__.invoke("font_add", { path: ${js(fs.existsSync(font) ? font : other)} })`);
    const there = all().length;
    await ev(`return __TAURI_INTERNALS__.invoke("font_remove", { file: ${js(added.file)} })`);
    if (!had && !all().length) fs.rmdirSync(path.join(data, "fonts"));
    check("Add a font, and remove it", !!added.name && there === 1 && !all().length, [added, there, all()]);
    await ev("await T.escape()");
  });

  // ---- the app
  await part("library", async () => {
    const dir = at("books");
    fs.mkdirSync(dir);
    fs.copyFileSync(path.join(root, "testfiles/book.epub"), path.join(dir, "book.epub"));
    fs.copyFileSync(path.join(root, "testfiles/comic.cbz"), path.join(dir, "comic.cbz"));
    await ev("const b = T.shown('button').find((b) => /^New tab/.test(b.title)); b.click(); await T.w(700)");
    const tabs = await ev("return T.shown('.home-tabs button').map((b) => b.innerText.trim())");
    await ev("T.shown('.home-tabs button').find((b) => /E-books/.test(b.innerText)).click(); await T.w(600)");
    await pick(dir);
    await ev("const b = T.shown('.home button').find((b) => /folder/i.test(b.innerText)); if (!b) throw new Error('no folder button: ' + T.shown('.home')[0].innerText); b.click()");
    const found = await ev("return T.until(() => T.shown('.home [class*=book]').length > 0 && !/No books/.test(T.shown('.home')[0].innerText), 10000)");
    check("Library: books in a folder", found, [tabs, await ev("return T.shown('.home')[0]?.innerText")]);
    await ev("await T.escape()");
  });
  await part("settings", async () => {
    await command("Settings…");
    await wait(600);
    const seen = [];
    for (const t of ["General", "Default app", "Themes", "Side bar", "Signing", "Text recognition", "Read aloud", "Office files", "Compare", "Keyboard shortcuts", "About"]) {
      await push(t, ".overlay", 500);
      seen.push([t, await ev("return T.shown('.overlay')[0].innerText.length")]);
    }
    check("Every page of Settings", seen.every(([, n]) => n > 200), seen);
    await ev("await T.escape()");
    await command("About Paginaut");
    await wait(400);
    check("About", await ev("return /0\\.9\\./.test(T.shown('.overlay')[0]?.innerText ?? '')"), "");
    await ev("await T.escape()");
    await command("Report a problem");
    await wait(900);
    await saveTo("report.txt");
    await push("Save this report", undefined, 800);
    check("Report a problem: save the report", (await made(at("report.txt"), 6000)) && /Paginaut/.test(fs.readFileSync(at("report.txt"), "utf8")), await toast());
    await ev("const b = T.shown('button').find((b) => /^Close/.test(b.ariaLabel ?? '') && b.closest('.signpane, .reportpane, aside')); b?.click()");
  });
  await part("tabs", async () => {
    await open(plain("tab-a.pdf", 1), plain("tab-b.pdf", 1));
    const a = await ev("return T.active()");
    await command("Next tab");
    const b = await ev("return T.active()");
    check("Next tab", a !== b, [a, b]);
    await command("Switch tab");
    await wait(400);
    const list = await ev("return T.shown('.tsw-row').map((e) => e.innerText).join()");
    check("Switch tab shows the open files", /tab-a/.test(list) && /tab-b/.test(list), list);
    await ev("await T.escape()");
    const n = (await ev("return T.tabs()")).length;
    await command("Close tab");
    await wait(600);
    check("Close tab", (await ev("return T.tabs()")).length === n - 1, n);
  });
} catch (e) {
  console.error(e);
  failures++;
} finally {
  await app?.stop();
  if (process.env.KEEP) for (const f of fs.readdirSync(tmp)) if (!/^(kept-|profile)/.test(f)) fs.cpSync(at(f), path.join(process.env.KEEP, f), { recursive: true });
  try {
    fs.rmSync(tmp, { recursive: true, force: true, maxRetries: 5 });
  } catch {}
}
console.log(failures ? `${failures} FAILED` : "ALL PASSED");
process.exit(failures ? 1 : 0);
