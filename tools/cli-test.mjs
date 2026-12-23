// Tests of the command line, as a script would use it: node tools/cli-test.mjs <paginaut(.exe)>
// Reads what it wrote with the mupdf package, not with Paginaut.
import { execFile } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import assert from "node:assert/strict";
import { test } from "node:test";
import { fileURLToPath } from "node:url";
import * as mupdf from "mupdf";

const exe = path.resolve(process.argv[2] ?? process.env.PAGINAUT ?? "");
if (!fs.existsSync(exe) || !fs.statSync(exe).isFile()) {
  console.error("Which paginaut? node tools/cli-test.mjs <path to paginaut(.exe)>");
  process.exit(2);
}
const testfiles = path.join(path.dirname(fileURLToPath(import.meta.url)), "..", "testfiles");
const root = fs.mkdtempSync(path.join(os.tmpdir(), "paginaut-cli-test-"));
process.on("exit", () => {
  for (const f of fs.readdirSync(root, { recursive: true })) fs.chmodSync(path.join(root, f), 0o755);
  fs.rmSync(root, { recursive: true, force: true });
});

/** Runs a command with --json, in `cwd`: its exit code and its answer. */
const cli = (cwd, ...args) =>
  new Promise((done) =>
    execFile(exe, ["--cli", ...args, "--json"], { cwd, encoding: "utf8", maxBuffer: 1 << 26 }, (err, out) => done({ code: err ? err.code : 0, ...JSON.parse(out || "{}") })),
  );
/** A folder of its own for each test (they run side by side). */
const folder = () => fs.mkdtempSync(path.join(root, "t"));
const open = (file) => mupdf.Document.openDocument(fs.readFileSync(file), "application/pdf");
const numbers = (doc) => Array.from({ length: doc.countPages() }, (_, i) => doc.loadPage(i).toStructuredText().asText().trim());
const turns = (doc) => Array.from({ length: doc.countPages() }, (_, i) => Number(doc.findPage(i).get("Rotate").valueOf() ?? 0) || 0);

/** A PDF with `pages` pages of 216 × 288 points, saying "Page 1" and so on; `each` adds to one. */
function pdf(file, pages = 3, each = () => {}) {
  const doc = new mupdf.PDFDocument();
  const font = doc.addSimpleFont(new mupdf.Font("Helvetica"));
  for (let i = 0; i < pages; i++) {
    const res = doc.newDictionary();
    const fonts = doc.newDictionary();
    fonts.put("F1", font);
    res.put("Font", fonts);
    const more = each(doc, res, i) ?? "";
    doc.insertPage(-1, doc.addPage([0, 0, 216, 288], 0, res, `BT /F1 18 Tf 40 200 Td (Page ${i + 1}) Tj ET ${more}`));
  }
  fs.writeFileSync(file, doc.saveToBuffer("").asUint8Array());
}
const png = (b) => ({ w: b.readUInt32BE(16), h: b.readUInt32BE(20), dpi: b.includes("pHYs") ? Math.round(b.readUInt32BE(b.indexOf("pHYs") + 4) * 0.0254) : 0 });

const run = (name, a, b) => test(name, { concurrency: true, ...(b ? a : {}) }, b ?? a);

run("a file beside the input that this run didn't make stays", async () => {
  const d = folder();
  pdf(path.join(d, "abc.pdf"));
  for (const f of ["abc.pdf.paginaut-tmp", "abc.pdf.paginaut-tmp2", "out.pdf.paginaut-tmp"]) fs.writeFileSync(path.join(d, f), `kept ${f}`);
  assert.equal((await cli(d, "pages", "abc.pdf", "--pages", "1", "-o", "out.pdf")).code, 0);
  assert.equal((await cli(d, "compress", "abc.pdf", "-o", "abc.pdf")).code, 0);
  assert.deepEqual(numbers(open(path.join(d, "out.pdf"))), ["Page 1"]);
  assert.equal(open(path.join(d, "abc.pdf")).countPages(), 3);
  assert.deepEqual(fs.readdirSync(d).sort(), ["abc.pdf", "abc.pdf.paginaut-tmp", "abc.pdf.paginaut-tmp2", "out.pdf", "out.pdf.paginaut-tmp"]);
  for (const f of fs.readdirSync(d)) if (/tmp/.test(f)) assert.equal(fs.readFileSync(path.join(d, f), "utf8"), `kept ${f}`);
});

run("a file that mayn't be written is left as it is, whatever is written", async () => {
  const d = folder();
  pdf(path.join(d, "abc.pdf"));
  for (const ext of ["pdf", "txt", "md", "docx", "png", "tiff"]) {
    const f = path.join(d, `there.${ext}`);
    fs.writeFileSync(f, "old");
    fs.chmodSync(f, 0o444);
    const r = await cli(d, "convert", "abc.pdf", "--pages", "2", "-o", f);
    assert.equal(r.code, 1, `${ext}: ${JSON.stringify(r)}`);
    assert.equal(fs.readFileSync(f, "utf8"), "old", ext);
  }
  assert.deepEqual(fs.readdirSync(d).filter((f) => !/^(abc|there)\.\w+$/.test(f)), []);
});

run("Markdown that can't be written leaves the pictures there alone, and one that can names them so nothing's lost", async () => {
  const d = folder();
  const picture = (doc, res) => {
    const pix = new mupdf.Pixmap(mupdf.ColorSpace.DeviceRGB, [0, 0, 60, 60], false);
    pix.clear(90);
    const x = doc.newDictionary();
    x.put("Im1", doc.addImage(new mupdf.Image(pix)));
    res.put("XObject", x);
    return "q 100 0 0 100 40 60 cm /Im1 Do Q";
  };
  pdf(path.join(d, "photo.pdf"), 1, picture);
  const files = path.join(d, "photo_files");
  fs.mkdirSync(files);
  fs.writeFileSync(path.join(files, "picture-1.png"), "mine!");
  fs.writeFileSync(path.join(d, "photo.md"), "old");
  fs.chmodSync(path.join(d, "photo.md"), 0o444);
  assert.equal((await cli(d, "convert", "photo.pdf", "-o", "photo.md")).code, 1);
  assert.equal(fs.readFileSync(path.join(files, "picture-1.png"), "utf8"), "mine!");
  assert.equal(fs.readFileSync(path.join(d, "photo.md"), "utf8"), "old");
  assert.deepEqual(fs.readdirSync(files), ["picture-1.png"]);
  // Nothing of that name yet: the picture that's there isn't this file's.
  fs.chmodSync(path.join(d, "photo.md"), 0o644);
  fs.rmSync(path.join(d, "photo.md"));
  assert.equal((await cli(d, "convert", "photo.pdf", "-o", "photo.md")).code, 0);
  assert.equal(fs.readFileSync(path.join(files, "picture-1.png"), "utf8"), "mine!");
  const named = /\(<(photo_files\/[^>]+)>\)/.exec(fs.readFileSync(path.join(d, "photo.md"), "utf8"))[1];
  assert.equal(png(fs.readFileSync(path.join(d, named))).w, 60);
  // Made again over itself: the same names, no pile of old pictures.
  const before = fs.readdirSync(files).sort();
  assert.equal((await cli(d, "convert", "photo.pdf", "-o", "photo.md")).code, 0);
  assert.deepEqual(fs.readdirSync(files).sort(), before);
  assert.equal(fs.readFileSync(path.join(files, "picture-1.png"), "utf8"), "mine!");
  assert.deepEqual(fs.readdirSync(d).sort(), ["photo.md", "photo.pdf", "photo_files"]);
});

run("a page taken twice is two pages", async () => {
  const d = folder();
  pdf(path.join(d, "abc.pdf"));
  assert.equal((await cli(d, "pages", "abc.pdf", "--pages", "3,3,2", "-o", "dup.pdf")).code, 0);
  const dup = open(path.join(d, "dup.pdf"));
  assert.deepEqual(numbers(dup), ["Page 3", "Page 3", "Page 2"]);
  assert.notEqual(dup.findPage(0).asIndirect(), dup.findPage(1).asIndirect());
  assert.equal((await cli(d, "rotate", "dup.pdf", "--pages", "1", "--angle", "90", "-o", "turned.pdf")).code, 0);
  assert.deepEqual(turns(open(path.join(d, "turned.pdf"))), [90, 0, 0]);
});

run("a comment on a page taken twice is two comments", async () => {
  const d = folder();
  pdf(path.join(d, "abc.pdf"));
  const doc = open(path.join(d, "abc.pdf"));
  const a = doc.loadPage(0).createAnnotation("Text");
  a.setRect([10, 10, 30, 30]);
  a.setContents("hello");
  a.update();
  fs.writeFileSync(path.join(d, "noted.pdf"), doc.saveToBuffer("").asUint8Array());
  assert.equal((await cli(d, "pages", "noted.pdf", "--pages", "1,1", "-o", "dup.pdf")).code, 0);
  const dup = open(path.join(d, "dup.pdf"));
  const on = [0, 1].map((i) => dup.findPage(i).get("Annots").get(0));
  assert.notEqual(on[0].asIndirect(), on[1].asIndirect());
  on.forEach((x, i) => assert.equal(x.get("P").asIndirect(), dup.findPage(i).asIndirect(), `comment ${i + 1} belongs to its page`));
  assert.deepEqual([0, 1].map((i) => dup.loadPage(i).getAnnotations()[0].getContents()), ["hello", "hello"]);
});

run("an empty choice is wrong usage, and nothing is written", async () => {
  const d = folder();
  pdf(path.join(d, "abc.pdf"));
  const tries = [
    ["pages", "abc.pdf", "--pages", "", "-o", "out.pdf"],
    ["pages", "abc.pdf", "--pages", " , ", "-o", "out.pdf"],
    ["compress", "abc.pdf", "--pages", "", "-o", "out.pdf"],
    ["render", "abc.pdf", "--pages=", "-o", "out"],
    ["split", "abc.pdf", "--parts", ";", "-o", "out"],
    ["split", "abc.pdf", "--parts", "", "-o", "out"],
    ["split", "abc.pdf", "--parts", "1;;3", "-o", "out"],
    ["split", "abc.pdf", "--every", "", "-o", "out"],
    ["protect", "abc.pdf", "--open-password", "", "--owner-password", "x", "--deny", "copy", "-o", "out.pdf"],
    ["pages", "abc.pdf", "--pages", "1", "-o", ""],
  ];
  for (const t of tries) {
    const r = await cli(d, ...t);
    assert.deepEqual([r.code, r.error], [2, "usage"], `${t.join(" ")}: ${JSON.stringify(r)}`);
  }
  assert.deepEqual(fs.readdirSync(d), ["abc.pdf"]);
  assert.equal((await cli(d, "split", "abc.pdf", "--parts", "1;2-3;", "-o", "out")).files.length, 2);
});

run("the resolution said is the one used", async () => {
  const d = folder();
  pdf(path.join(d, "abc.pdf"), 1);
  for (const [command, dpi, code] of [["render", 12, 2], ["render", 36, 0], ["render", 720, 0], ["render", 1201, 2], ["convert", 35, 2], ["convert", 600, 0], ["convert", 720, 2]]) {
    const out = `${command}-${dpi}.png`;
    const r = await cli(d, command, "abc.pdf", "--dpi", String(dpi), "-o", out);
    assert.equal(r.code, code, `${command} ${dpi}: ${JSON.stringify(r)}`);
    if (code) continue;
    const p = png(fs.readFileSync(path.join(d, out)));
    assert.deepEqual([p.w, p.h], [Math.round(3 * dpi), Math.round(4 * dpi)], out);
    if (p.dpi) assert.equal(p.dpi, dpi, `${out} says its resolution`);
  }
});

run("merging a locked file: the password's exit code", async () => {
  const d = folder();
  pdf(path.join(d, "abc.pdf"));
  pdf(path.join(d, "one.pdf"), 1);
  assert.equal((await cli(d, "protect", "one.pdf", "--open-password", "reader", "-o", "locked.pdf")).code, 0);
  for (const pw of [[], ["--password", "no"]]) {
    const r = await cli(d, "merge", "abc.pdf", "locked.pdf", "-o", "merged.pdf", ...pw);
    assert.deepEqual([r.code, r.error], [3, "password"], JSON.stringify(r));
    assert.doesNotMatch(r.message, /PASSWORD:/);
    assert.match(r.message, /locked\.pdf/);
  }
  const r = await cli(d, "merge", "abc.pdf", "locked.pdf", "-o", "merged.pdf", "--password", "reader");
  assert.deepEqual([r.code, r.pages], [0, 4]);
});

run("a page rendered twice is two pictures", async () => {
  const d = folder();
  pdf(path.join(d, "abc.pdf"));
  const r = await cli(d, "render", "abc.pdf", "--pages", "2,2,1,2", "-o", "twice");
  assert.equal(new Set(r.files).size, 4);
  assert.equal(fs.readdirSync(path.join(d, "twice")).length, 4);
  assert.match(r.files[0], /abc-002\.png$/);
});

run("a repeated page with a table: every sheet has a name of its own", async () => {
  const d = folder();
  const lines = Array.from({ length: 4 }, (_, i) => `40 ${60 + i * 30} m 180 ${60 + i * 30} l S ${40 + (i * 140) / 3} 60 m ${40 + (i * 140) / 3} 150 l S`).join(" ");
  const cells = Array.from({ length: 9 }, (_, i) => `BT /F1 9 Tf ${46 + (i % 3) * 46} ${70 + Math.floor(i / 3) * 30} Td (c${i}) Tj ET`).join(" ");
  pdf(path.join(d, "table.pdf"), 1, () => `${lines} ${cells}`);
  const r = await cli(d, "convert", "table.pdf", "--pages", "1,1,1", "-o", "table.xlsx");
  assert.equal(r.code, 0, JSON.stringify(r));
  // (The names are in the archive's workbook.xml, read by the mupdf package as any zip.)
  const names = await sheetNames(path.join(d, "table.xlsx"));
  assert.equal(names.length, 3);
  assert.equal(new Set(names.map((n) => n.toLowerCase())).size, 3, names.join(", "));
});

/** The sheet names in an Excel file: workbook.xml, found through the zip's own list and unpacked. */
async function sheetNames(file) {
  const { inflateRawSync } = await import("node:zlib");
  const b = fs.readFileSync(file);
  for (let at = b.indexOf("PK\x01\x02"); at >= 0; at = b.indexOf("PK\x01\x02", at + 4)) {
    const [method, size, nameLen, local] = [b.readUInt16LE(at + 10), b.readUInt32LE(at + 20), b.readUInt16LE(at + 28), b.readUInt32LE(at + 42)];
    if (b.toString("utf8", at + 46, at + 46 + nameLen) !== "xl/workbook.xml") continue;
    const from = local + 30 + b.readUInt16LE(local + 26) + b.readUInt16LE(local + 28);
    const data = b.subarray(from, from + size);
    return [...(method ? inflateRawSync(data) : data).toString("utf8").matchAll(/<sheet name="([^"]*)"/g)].map((m) => m[1]);
  }
  return [];
}

run("a repair says how many pages it saved, and how many it couldn't", { skip: !fs.existsSync(path.join(testfiles, "broken.pdf")) }, async () => {
  const d = folder();
  const r = await cli(d, "repair", path.join(testfiles, "broken.pdf"), "-o", "fixed.pdf");
  assert.equal(r.code, 0, JSON.stringify(r));
  const there = open(path.join(d, "fixed.pdf")).countPages();
  const before = (await cli(d, "info", path.join(testfiles, "broken.pdf"))).pages;
  assert.equal(r.pages, there);
  assert.equal(r.pagesLost ?? 0, before - there);
});
