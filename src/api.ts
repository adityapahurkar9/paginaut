// Typed wrappers over the Rust backend.
import { Channel, invoke as call, type InvokeArgs } from "@tauri-apps/api/core";
import { getCurrentWindow } from "@tauri-apps/api/window";
import { logFailure } from "./errors";

/** Commands whose failures the user sees as something going wrong (not "no such page", not a stopped job): they go
 *  to the error log (errors.ts), cleaned of paths and names. */
const LOGGED = new Set([
  "open_document", "save_document", "save_with", "save_parts", "save_flattened", "save_repaired", "insert_pages", "merge_files", "split_by_size",
  "stamp_pages", "edit_text", "picture_save", "save_pictures", "table_save", "attachment_save", "redact_apply", "sanitize", "pdfa_save",
  "office_convert", "office_install", "convert_from_pdf", "compare_run", "print_doc", "markdown_save", "ocr_run", "ocr_download", "piper_download",
  "update_install", "font_add", "skin_set",
]);

/** Commands that change the open document `doc`. */
const CHANGES = new Set([
  "insert_pages", "insert_blank", "insert_from_open", "page_size", "stamp_pages", "remove_stamps", "set_outline", "set_page_labels", "set_properties",
  "picture_edit", "edit_text", "redact_mark", "redact_clear", "redact_apply", "sanitize", "attachment_add", "attachment_remove", "annot_edit",
  "widget_set", "widget_toggle", "doc_undo", "form_reset", "ocr_run", "ocr_remove",
]);
/** Changes on their way, per document, and the documents that take none now (being saved: see holdChanges). */
const underWay = new Map<number, Set<Promise<unknown>>>();
const held = new Map<number, number>();

/**
 * From now on the document takes no changes (they fail, saying why), until the function this gives back is called. A
 * change made while the file is being written wouldn't be in it, and would be taken for saved, or land on another page
 * when the save moved pages. Resolves once the changes already on their way are in.
 */
export async function holdChanges(doc: number): Promise<() => void> {
  held.set(doc, (held.get(doc) ?? 0) + 1);
  await Promise.allSettled(underWay.get(doc) ?? []);
  // What they lead to in the app (an undo step, pages shown) comes right after them.
  await new Promise((r) => setTimeout(r));
  let done = false;
  return () => {
    if (done) return;
    done = true;
    const n = held.get(doc)! - 1;
    if (n) held.set(doc, n);
    else held.delete(doc);
  };
}

function invoke<T>(cmd: string, args?: InvokeArgs): Promise<T> {
  const doc = CHANGES.has(cmd) ? (args as { doc?: number } | undefined)?.doc : undefined;
  if (doc !== undefined && held.has(doc)) return Promise.reject("the file is being saved. Try again when that's done.");
  const p = call<T>(cmd, args);
  if (doc !== undefined) {
    const set = underWay.get(doc) ?? underWay.set(doc, new Set()).get(doc)!;
    set.add(p);
    const gone = () => {
      set.delete(p);
      if (!set.size && underWay.get(doc) === set) underWay.delete(doc);
    };
    p.then(gone, gone);
  }
  return LOGGED.has(cmd) ? p.catch((e) => { logFailure(cmd, e); throw e; }) : p;
}

/** How a print goes: this many pages chosen, a page drawn, all handed to the printer (Linux: too late to stop). */
export type PrintEvent = { kind: "started"; total: number } | { kind: "page"; done: number } | { kind: "sending" };

export type Quad = [number, number, number, number, number, number, number, number];

export interface DocInfo {
  docId: number;
  path: string;
  pageCount: number;
  needsPassword: boolean;
  isPdf: boolean;
  reflowable: boolean;
  format: string;
  title: string;
  author: string;
  fileSize: number;
  firstSize: [number, number];
  /** An Office file shown through a PDF made from it (`path` is that PDF, in the app's cache). */
  converted: Converted | null;
  /** An EPUB made from a PDF (pinned lines, words in pieces), shown as the PDF it was made from; saveRepaired keeps it. */
  repaired: boolean;
  /**
   * Set by a save that wrote everything but couldn't put it in the file's place (why): the document goes on from that
   * copy, with page edits applied and nothing to undo, and its changes still have to be saved.
   */
  notSaved?: string;
}

export interface Converted {
  /** The Office file. */
  from: string;
  engine: OfficeEngine;
  engineName: string;
}

/** Office converters: Microsoft Office, LibreOffice, or MuPDF's own text preview. */
export type OfficeEngine = "msoffice" | "libreoffice" | "builtin";

export interface OfficeEngines {
  msoffice: { word: boolean; excel: boolean; powerpoint: boolean; version: string } | null;
  /** A LibreOffice installed on the system. */
  installed: { version: string; path: string; size: number } | null;
  /** Paginaut's own LibreOffice. */
  pack: { version: string; path: string; size: number } | null;
  preference: "auto" | OfficeEngine;
}

/** Converting the document's pages to another format (the Convert menu). */
export type ExportFormat = "docx" | "xlsx" | "pptx" | "md" | "png" | "jpg" | "tiff" | "txt";
export interface ExportRequest {
  doc: number;
  order: number[];
  /** Where each of those pages is shown (0-based), for the numbers in file and sheet names. */
  shown?: number[];
  rot: number[];
  format: ExportFormat;
  out: string;
  engine: OfficeEngine | null;
  dpi: number | null;
}
export interface ExportDone {
  files: string[];
  by: string;
  note: string;
}

/** Compare: marks of a change on one side. */
export interface CompareMarks {
  /** Documents: [page, x0, y0, x1, y1] in points (zero width: where the other side's words would go). */
  boxes: [number, number, number, number, number][];
  /** Text read from an Office file: [block, cell, from, to] (from = to: where the other side's words would go). */
  spans: [number, number, number, number][];
  /** [page or block, y]. */
  at: [number, number];
}
export type ChangeKind = "changed" | "added" | "removed" | "moved" | "picture";
export interface CompareChange {
  kind: ChangeKind;
  a: CompareMarks;
  b: CompareMarks;
  old: string;
  new: string;
  /** "Slide 3", "Sheet1 · B7". */
  place?: string;
}
/** A paragraph, heading, slide or sheet title, or a row of cells, read from an Office file. */
export interface TextBlock {
  k: "h" | "p" | "slide" | "sheet" | "row";
  t: string[];
  refs?: string[];
}
export interface CompareOutcome {
  changes: CompareChange[];
  /** Places that match: [a page or block, a y, b page or block, b y]. */
  anchors: [number, number, number, number][];
  aBlocks: TextBlock[] | null;
  bBlocks: TextBlock[] | null;
  words: [number, number];
  rough: boolean;
  picturePages: number | null;
}
export interface CompareSideReq {
  path: string;
  doc: number | null;
  fixed: boolean;
}
export interface CompareOptions {
  matchCase: boolean;
  skipEdges: boolean;
  pictures: boolean;
}
export type CompareEvent =
  | { kind: "reading"; side: "a" | "b"; done: number; total: number }
  | { kind: "comparing" }
  | { kind: "pictures"; done: number; total: number };

export type InstallStage = "finding" | "downloading" | "checking" | "unpacking" | "preparing";
export type InstallEvent = { kind: "progress"; stage: InstallStage; done: number; total: number };

/** A file to take pages from: all of them, or `pages` (0-based). */
export interface InsertSource {
  path: string;
  pages?: number[];
  password?: string;
}

/** One piece of a stamp: text laid out in a box, or a picture filling it; matrix places the box on the page. */
export interface StampPart {
  text?: string;
  image?: string;
  font?: "sans-serif" | "serif" | "monospace";
  size?: number;
  color?: [number, number, number];
  bold?: boolean;
  align?: "left" | "center" | "right";
  width: number;
  height?: number;
  /** Text: the box's top (0), middle (1) or bottom (2) is at y = 0. */
  valign?: 0 | 1 | 2;
  matrix: [number, number, number, number, number, number];
  opacity?: number;
}

/** A file's page count and kind; `locked`: it needs a password (none or a wrong one given). */
export interface Peek {
  pages: number;
  isPdf: boolean;
  locked: boolean;
}

/** Pages added at the end of a document: source indices first..first + count - 1. */
export interface Inserted {
  first: number;
  count: number;
  sizes: [number, number][];
}

/** Page labels from page index s: style D (1, 2), r (i, ii), R (I, II), a (a, b), A (A, B) or "" (prefix only). */
export interface LabelRange {
  s: number;
  st: "D" | "r" | "R" | "a" | "A" | "";
  p: string;
  n: number;
}

/** A picture on a page: r (relative to the page origin), size in pixels, how it's stored
 *  (k "jpg"/"jp2"/"png"), m: has transparency, n: stored bytes, id: same picture, same id. */
export interface Picture {
  r: [number, number, number, number];
  w: number;
  h: number;
  k: string;
  m: number;
  n: number;
  id: string;
}

/** A paragraph as the text editor sees it: box, lines [x0, y0, x1, y1, baseline], size, baseline to
 *  baseline (lead), colour, bold, italic, serif, monospace, alignment (l, r, c, j), font name, text. */
export interface Paragraph {
  r: [number, number, number, number];
  l: [number, number, number, number, number][];
  /** How many pictures the page draws before this paragraph (later is on top). */
  z: number;
  s: number;
  lead: number;
  c: string;
  b: number;
  i: number;
  serif: number;
  mono: number;
  a: "l" | "r" | "c" | "j";
  font: string;
  t: string;
  /** The text in runs of one style ([text, 1 bold | 2 italic]) when it mixes them. */
  u?: [string, number][];
  /** How wide new text can be before it wraps, where that's more than the paragraph is. */
  room?: number;
}

/** A table read from a page: where (relative to the page origin), its column and row lines,
 *  and its cells as [row, column, rows spanned, columns spanned, text]. */
export interface Table {
  r: [number, number, number, number];
  xs: number[];
  ys: number[];
  cells: [number, number, number, number, string][];
}

/** A file embedded in a PDF: on the document (page -1) or pinned to a page; modified: seconds since 1970, or -1. */
export interface Attachment {
  i: number;
  page: number;
  size: number;
  modified: number;
  name: string;
  mime: string;
  desc: string;
}

/** A PDF's protection: method "AES"/"RC4" (with bits) or "" when none; perms: PDF permission bits;
 *  owner: its protection can be changed (opened with the permissions password, or it has none). */
export interface Security {
  method: string;
  bits: number;
  perms: number;
  owner: boolean;
  opens: boolean;
  repaired: boolean;
}

/** Beyond a plain save: new protection, compression (0 lossless, 1 smaller, 2 smallest), or a clean rewrite. */
export interface SaveOptions {
  protect?: { remove?: boolean; user?: string; owner?: string; perms?: number };
  compress?: 0 | 1 | 2;
  rewrite?: boolean;
}

export interface Properties {
  title: string;
  author: string;
  subject: string;
  keywords: string;
  creator?: string;
  producer?: string;
  created?: string;
  modified?: string;
  /** The PDF/A part and level the file says it meets ("PDF/A-2b"), or "". */
  pdfa?: string;
}

/** A PDF/A check (engine/pdfa.rs): what the file claims, and each rule it breaks. */
/** Where words that were removed still are in a document. */
export interface Leftovers {
  /** Pages of the file whose text has them, with the words. */
  pages: [number, string[]][];
  /** kind: tag, bookmark, details, comment, field, link, file, script or other. */
  places: { kind: string; page: number | null; word: string; text: string }[];
  /** Pages whose text couldn't be read. */
  unread: number[];
}

export interface PdfaReport {
  claim: { part: number; conformance: string } | null;
  part: number;
  /** pages: page numbers from 1 (empty: the document's); fix: Save as PDF/A puts it right. */
  issues: { id: string; text: string; pages: number[]; fix: boolean }[];
  /** Signatures in the document: a PDF/A copy is a new file, so they won't be valid in it. */
  signed: number;
}

/** Problems a document's unsaved changes would bring to a file that says it's PDF/A (none there before). */
export interface PdfaChanges {
  part: number;
  issues: PdfaReport["issues"];
}

export interface PdfaSaved {
  path: string;
  done: string[];
  /** Fonts that couldn't be put in as they are (not on this computer, or their licence forbids it), and what was instead. */
  substitutes: string[];
  left: PdfaReport;
}

export interface OutlineItem {
  t: string;
  p: number;
  y: number;
  k?: OutlineItem[];
}

export interface LinkItem {
  r: [number, number, number, number];
  u?: string;
  p?: number;
  y?: number;
}

export interface SystemInfo {
  cpus: number;
  workers: number;
  totalMemory: number;
  busy: number;
  queued: number;
  processMemory: number;
  uptimeMs: number;
}

export type SearchEvent =
  | { kind: "hits"; page: number; hits: number[][]; snippets: string[] }
  | { kind: "scanned"; from: number; to: number }
  | { kind: "done"; complete: boolean; error: string | null; limited: boolean };

/** A form field on a page (see fo_widgets_json). */
export interface Widget {
  n: number;
  t: "text" | "checkbox" | "radio" | "combo" | "list" | "signature" | "button" | "unknown";
  r: [number, number, number, number];
  name: string;
  v: string;
  ff: number;
  ro?: 1;
  fs: number;
  q: number;
  max?: number;
  fmt?: number;
  /** The value as the form's format script shows it (when different). */
  fv?: string;
  on?: number;
  opts?: [string, string][];
  multi?: 1;
  signed?: 1;
}

/** An annotation on a page (see fo_annots_json); coordinates relative to the page's top-left. */
export interface Annot {
  n: number;
  t: string;
  r: [number, number, number, number];
  c?: number[];
  ic?: number[];
  o: number;
  bw?: number;
  text: string;
  author?: string;
  date: number;
  icon?: string;
  q?: number[];
  ink?: number[][];
  line?: [number, number, number, number];
  le?: [number, number];
  fs?: number;
  tc?: number[];
}

/** Properties sent when creating or changing an annotation. */
export interface AnnotProps {
  rect?: number[];
  quads?: number[];
  ink?: number[][];
  line?: number[];
  lineEndings?: number[];
  color?: number[];
  interior?: number[];
  opacity?: number;
  border?: number;
  icon?: string;
  font?: [string, number, number[]];
  /** Base64 PNG/JPEG. */
  image?: string;
  contents?: string;
}

export interface FormChange {
  accepted: boolean;
  /** The document differs from the file on disk. */
  changed: boolean;
}

export type ReflowEvent =
  | { kind: "page"; page: number; data: string }
  | { kind: "done"; complete: boolean; error: string | null };

export type OcrEvent =
  | { kind: "progress"; done: number; total: number }
  | { kind: "done"; end: import("./ocr").OcrEnd };

export interface EngineSearchOptions {
  matchCase: boolean;
  regex: boolean;
  /** Only matches that are whole words (in any script). */
  wholeWord?: boolean;
  snippets: boolean;
  /** Page to start from; results near it arrive first. */
  start: number;
}

/** What a check of Paginaut's releases found. */
export interface UpdateChecked {
  current: string;
  available: { version: string; notes: string; date: string } | null;
  /** No release has been published yet. */
  nonePublished: boolean;
}

/** Settings › Default app: this copy may offer itself only when installed. */
export interface DefaultApps {
  installed: boolean;
  kinds: DefaultKind[];
}

/** A kind of file Paginaut can be offered for in Windows (Settings › Default app). */
export interface DefaultKind {
  id: string;
  name: string;
  exts: string[];
  core: boolean;
  /** Files other apps own (Office files, pictures): shown apart. */
  others: boolean;
  /** Paginaut is offered for it (Open with, Default apps). */
  offered: boolean;
  /** How many of its extensions open in Paginaut now. */
  defaultFor: number;
}

export const api = {
  /** Opens a file; an Office file through a PDF made with `engine` (default: the preferred one). */
  open: (path: string, engine?: OfficeEngine) => invoke<DocInfo>("open_document", { path, engine: engine ?? null }),
  unlock: (doc: number, password: string) => invoke<DocInfo | null>("unlock_document", { doc, password }),
  close: (doc: number) => invoke<void>("close_document", { doc }),
  trim: (doc: number) => invoke<void>("trim_document", { doc }),
  memoryLevel: (low: boolean) => invoke<void>("memory_level", { low }),
  save: (doc: number, order: number[], rot: number[], target: string | null) =>
    invoke<DocInfo>("save_document", { doc, order, rot, target }),
  pageSizes: (doc: number) => invoke<[number, number][]>("page_sizes", { doc }),
  /** Adds pages of other files at the end of the document (one undo step); the page order puts them in place. */
  insertPages: (doc: number, sources: InsertSource[], fit: [number, number] | null) => invoke<Inserted>("insert_pages", { doc, sources, fit }),
  insertBlank: (doc: number, w: number, h: number, count: number) => invoke<Inserted>("insert_blank", { doc, w, h, count }),
  /** Combines files into a new PDF at `target`; returns its page count. */
  mergeFiles: (sources: InsertSource[], fit: [number, number] | null, bookmarks: boolean, target: string) =>
    invoke<number>("merge_files", { sources, fit, bookmarks, target }),
  /** Copies pages of another open document to the end of this one (one undo step). */
  insertFromOpen: (doc: number, from: number, pages: number[]) => invoke<Inserted>("insert_from_open", { doc, from, pages }),
  /** Writes pages (document indices) to new PDFs; `rot` per document page. Returns each file's size. */
  saveParts: (doc: number, parts: { pages: number[]; path: string }[], rot: number[]) => invoke<number[]>("save_parts", { doc, parts, rot }),
  /** Groups pages (document indices, in order) into parts of about maxBytes. */
  splitBySize: (doc: number, order: number[], maxBytes: number) => invoke<number[][]>("split_by_size", { doc, order, maxBytes }),
  /** Crops and/or resizes pages (one undo step); returns their new sizes. */
  pageSize: (
    doc: number,
    ops: { page: number; crop: [number, number, number, number]; size?: [number, number] }[],
    opts: { fit: number; anchor: [number, number]; remove: boolean; fill: number; color: [number, number, number] },
  ) => invoke<[number, number][]>("page_size", { doc, ops, opts }),
  contentBox: (doc: number, page: number) => invoke<[number, number, number, number] | null>("content_box", { doc, page }),
  pageSizesOf: (doc: number, pages: number[]) => invoke<[number, number][]>("page_sizes_of", { doc, pages }),
  /** Stamps pages (page numbers, headers, watermarks) as one undo step. */
  stampPages: (doc: number, pages: { page: number; parts: StampPart[] }[], kind: string, behind: boolean, replace: boolean) =>
    invoke<number>("stamp_pages", { doc, pages, kind, behind, replace }),
  /** Takes stamps of one kind off the pages; returns how many pages had some. */
  removeStamps: (doc: number, kind: string, pages: number[] | null) => invoke<number>("remove_stamps", { doc, kind, pages }),
  firstPageSize: (path: string) => invoke<[number, number]>("first_page_size", { path }),
  /** Replaces the bookmarks (one undo step). */
  setOutline: (doc: number, items: OutlineItem[]) => invoke<void>("set_outline", { doc, items }),
  pageLabelRanges: (doc: number) => invoke<LabelRange[]>("page_label_ranges", { doc }),
  /** Replaces the page labels (one undo step). */
  setPageLabels: (doc: number, ranges: LabelRange[]) => invoke<void>("set_page_labels", { doc, ranges }),
  properties: (doc: number) => invoke<Properties>("properties", { doc }),
  /** Sets title, author, subject and keywords (one undo step). */
  setProperties: (doc: number, props: Properties) => invoke<void>("set_properties", { doc, props }),
  saveWith: (doc: number, order: number[], rot: number[], target: string | null, opts: SaveOptions) =>
    invoke<DocInfo>("save_with", { doc, order, rot, target, opts }),
  security: (doc: number) => invoke<Security>("security", { doc }),
  /** own: only pictures in the page's own content (not comments, stamps or fields). */
  pictures: (doc: number, page: number, own = false) => invoke<Picture[]>("pictures", { doc, page, own }),
  /** 0 delete the picture at target, 1 move or resize it to dest, 2 replace it with the picture at path (into dest), 3 add that picture at dest. */
  pictureEdit: (doc: number, page: number, target: [number, number, number, number], action: 0 | 1 | 2 | 3, dest: [number, number, number, number], path: string | null) =>
    invoke<void>("picture_edit", { doc, page, target, action, dest, path }),
  /** A picture file's bytes (pictures only, up to 40 MB). */
  readPicture: (path: string) => invoke<ArrayBuffer>("read_picture", { path }),
  /** fmt 0 as stored, 1 PNG, 2 PDF. */
  pictureBytes: (doc: number, page: number, idx: number, fmt: number) => invoke<ArrayBuffer>("picture_bytes", { doc, page, idx, fmt }),
  /** Returns the path used (its extension follows the format). */
  pictureSave: (doc: number, page: number, idx: number, fmt: number, path: string) => invoke<string>("picture_save", { doc, page, idx, fmt, path }),
  savePictures: (doc: number, pages: number[], names: string[], min: number, fmt: number, dir: string, stem: string) =>
    invoke<{ saved: number; small: number; repeats: number }>("save_pictures", { doc, pages, names, min, fmt, dir, stem }),
  areaBytes: (doc: number, page: number, area: [number, number, number, number], rot: number, kind: "png" | "svg" | "pdf", dpi: number) =>
    invoke<ArrayBuffer>("area_bytes", { doc, page, area, rot, kind, dpi }),
  areaSave: (doc: number, page: number, area: [number, number, number, number], rot: number, kind: "png" | "svg" | "pdf", dpi: number, path: string) =>
    invoke<void>("area_save", { doc, page, area, rot, kind, dpi, path }),
  areaText: (doc: number, page: number, area: [number, number, number, number]) => invoke<string>("area_text", { doc, page, area }),
  areaTexts: (doc: number, page: number, areas: [number, number, number, number][]) => invoke<string[]>("area_texts", { doc, page, areas }),
  /** A page's words with their boxes (relative to the page origin): [text, x0, y0, x1, y1, flags] each, as JSON. */
  pageWords: (doc: number, page: number) => invoke<string>("page_words", { doc, page }),
  paragraphs: (doc: number, page: number) => invoke<Paragraph[]>("paragraphs", { doc, page }),
  /** Replaces a paragraph's text (one undo step in the engine). */
  /** With `runs`, the new text in runs of one style ([text, 1 bold | 2 italic]). */
  editText: (doc: number, page: number, edit: { para: Paragraph; text: string; runs?: [string, number][] }) => invoke<void>("edit_text", { doc, page, edit }),
  tables: (doc: number, page: number) => invoke<Table[]>("tables", { doc, page }),
  /** The table in `area`; with two or more column lines, exactly those columns. */
  /** The table in `area`: found (no lines given), or with exactly these column lines, and row lines too if given. */
  tableIn: (doc: number, page: number, area: [number, number, number, number], cols: number[], rows: number[] = []) =>
    invoke<Table | null>("table_in", { doc, page, area, cols, rows }),
  /** Writes a table at `path` (.csv or .xlsx). */
  tableSave: (table: Table, path: string) => invoke<void>("table_save", { table, path }),
  attachments: (doc: number) => invoke<Attachment[]>("attachments", { doc }),
  /** Saves at `path`, or into folder `dir` under its own name; returns the path used. */
  attachmentSave: (doc: number, i: number, path: string | null, dir: string | null) => invoke<string>("attachment_save", { doc, i, path, dir }),
  attachmentOpen: (doc: number, i: number) => invoke<void>("attachment_open", { doc, i }),
  /** Adds redaction marks (text quads or areas, relative to the page origin) as one undo step; returns how many. */
  redactMark: (doc: number, marks: { page: number; quads?: number[]; rect?: [number, number, number, number] }[], author: string) =>
    invoke<number>("redact_mark", { doc, marks, author }),
  /** Pages with redaction marks: [page, marks]. */
  redactionPages: (doc: number) => invoke<[number, number][]>("redaction_pages", { doc }),
  redactClear: (doc: number) => invoke<number>("redact_clear", { doc }),
  /** Applies every mark (one undo step): removes what's under them, or with `cover` only covers it.
   *  left: letters still readable under the boxes (0 when removing worked). terms: what to look for in the rest of the
   *  document (redactLeftovers); `more`: not everything that was removed is in it. */
  redactApply: (doc: number, cover: boolean, rgb: [number, number, number], label: string) =>
    invoke<{ pages: number; marks: number; left: number; terms: { words: string[]; more: boolean } }>("redact_apply", { doc, cover, rgb, label }),
  /** Where removed words still are: on pages, and beside them (bookmarks, title, comments…). Cancelling `sid` stops it. */
  redactLeftovers: (doc: number, words: string[], sid: number) => invoke<Leftovers>("redact_leftovers", { doc, words, sid }),
  /** Takes out metadata (1), scripts (2), attached files (4), comments (8), hidden text (16); one undo step. */
  sanitize: (doc: number, what: number) => invoke<{ meta: number; scripts: number; files: number; comments: number; hidden: number }>("sanitize", { doc, what }),
  /** Checks the document against PDF/A-`part` (1, 2 or 3) level b. */
  pdfaCheck: (doc: number, part: number) => invoke<PdfaReport>("pdfa_check", { doc, part }),
  /** Saves the pages in `order` (turned by `rot`) as a new PDF/A file at `out`, fixing what can be fixed, and checks it. */
  pdfaSave: (doc: number, order: number[], rot: number[], out: string, part: number) => invoke<PdfaSaved>("pdfa_save", { doc, order, rot, out, part }),
  /** For a file that says it's PDF/A: what its unsaved changes would break (null: it doesn't say so, or nothing). */
  pdfaChanges: (doc: number) => invoke<PdfaChanges | null>("pdfa_changes", { doc }),
  /** Makes the document's changes keep it PDF/A-`part` before it's saved (one undo step). */
  pdfaKeep: (doc: number, part: number) => invoke<Pick<PdfaSaved, "done" | "substitutes">>("pdfa_keep", { doc, part }),
  /** Attaches the file at `path` to the document (one undo step in the engine). */
  attachmentAdd: (doc: number, path: string) => invoke<void>("attachment_add", { doc, path }),
  /** Removes attachment `i`: off the document's list, or its pin off its page (one undo step). */
  attachmentRemove: (doc: number, i: number) => invoke<void>("attachment_remove", { doc, i }),
  /** Checks the permissions password; when right the app keeps it, so the protection can be changed. */
  checkOwner: (doc: number, password: string) => invoke<boolean>("check_owner", { doc, password }),
  existingFiles: (paths: string[]) => invoke<string[]>("existing_files", { paths }),
  peekFile: (path: string, password?: string) => invoke<Peek>("peek_file", { path, password: password ?? null }),
  pageLabel: (doc: number, page: number) => invoke<string>("page_label", { doc, page }),
  pageLabels: (doc: number) => invoke<string[] | null>("page_labels", { doc }),
  outline: (doc: number) => invoke<OutlineItem[]>("outline", { doc }),
  links: (doc: number, page: number) => invoke<LinkItem[]>("page_links", { doc, page }),
  images: (doc: number, page: number) => invoke<[number, number, number, number][]>("page_images", { doc, page }),
  /** The word (3), paragraph (4) or page (5) near point `p` as a character range [from, to) and its quads. */
  textRange: (doc: number, page: number, p: [number, number], mode: 3 | 4 | 5) =>
    invoke<{ range: [number, number]; quads: Quad[] } | null>("text_range", { doc, page, p, mode }),
  rangeCopy: (doc: number, page: number, from: number, to: number) => invoke<string>("text_range_copy", { doc, page, from, to }),
  select: (doc: number, page: number, a: [number, number], b: [number, number], mode: 0 | 1 | 2) =>
    invoke<Quad[]>("text_select", { doc, page, a, b, mode }),
  copy: (doc: number, page: number, a: [number, number], b: [number, number]) =>
    invoke<string>("text_copy", { doc, page, a, b }),
  pageText: (doc: number, page: number) => invoke<string>("page_text", { doc, page }),
  textStats: (doc: number, page: number) => invoke<{ chars: number }>("page_text_stats", { doc, page }),
  search: (doc: number, needle: string, opts: EngineSearchOptions, sid: number, onEvent: (e: SearchEvent) => void) => {
    const ch = new Channel<SearchEvent>();
    ch.onmessage = onEvent;
    return invoke<void>("search", { doc, needle, opts, sid, onEvent: ch });
  },
  /** Streams every page's reflow content (JSON per page), starting at `start`. */
  reflow: (doc: number, start: number, sid: number, onEvent: (e: ReflowEvent) => void) => {
    const ch = new Channel<ReflowEvent>();
    ch.onmessage = onEvent;
    return invoke<void>("reflow", { doc, start, sid, onEvent: ch });
  },
  annots: (doc: number, page: number) => invoke<string>("annots", { doc, page }).then((j) => JSON.parse(j) as Annot[]),
  docAnnots: (doc: number) =>
    invoke<string>("doc_annots", { doc }).then((j) => JSON.parse(j) as { p: number; n: number; t: string; text: string; author: string; date: number }[]),
  annotEdit: (doc: number, page: number, req: { num?: number; kind?: string; props?: AnnotProps; delete?: boolean; author?: string }) =>
    invoke<{ num: number; changed: boolean }>("annot_edit", { doc, page, ...req }),
  userName: () => invoke<string>("user_name"),
  formsInit: (doc: number) => invoke<{ fields: number; xfa: boolean }>("forms_init", { doc }),
  widgets: (doc: number, page: number) => invoke<string>("widgets", { doc, page }).then((j) => JSON.parse(j) as Widget[]),
  widgetSet: (doc: number, page: number, num: number, value: string) => invoke<FormChange>("widget_set", { doc, page, num, value }),
  widgetToggle: (doc: number, page: number, num: number) => invoke<FormChange>("widget_toggle", { doc, page, num }),
  docUndo: (doc: number, redo: boolean) => invoke<FormChange>("doc_undo", { doc, redo }),
  formReset: (doc: number) => invoke<FormChange>("form_reset", { doc }),
  saveFlattened: (doc: number, target: string, order: number[], rot: number[], annots: boolean, readOnly = false) =>
    invoke<void>("save_flattened", { doc, target, order, rot, annots, readOnly }),
  /** A repaired e-book (DocInfo.repaired) saved as the PDF it's shown as, or as a flowing EPUB. */
  saveRepaired: (doc: number, target: string, pdf: boolean) => invoke<void>("save_repaired", { doc, target, pdf }),
  officeEngines: (fresh = false) => invoke<OfficeEngines>("office_engines", { fresh }),
  officeSetPreference: (preference: string) => invoke<void>("office_set_preference", { preference }),
  officeInstall: (onEvent: (e: InstallEvent) => void) => {
    const ch = new Channel<InstallEvent>();
    ch.onmessage = onEvent;
    return invoke<OfficeEngines>("office_install", { onEvent: ch });
  },
  officeInstallStop: () => invoke<void>("office_install_stop"),
  officeRemove: () => invoke<OfficeEngines>("office_remove"),
  /** A file into the PDF `out` (with `pdfa`, a PDF/A part: as PDF/A). left: what PDF/A it couldn't meet; substitutes: fonts that stood in. */
  /** engine "browser": a web page laid out by the browser engine (online: it may fetch from the internet). */
  officeConvert: (path: string, out: string, engine?: OfficeEngine | "browser", pdfa?: number, online?: boolean) =>
    invoke<{ by: string; left: string[]; substitutes: string[] }>("office_convert", { path, out, engine: engine ?? null, pdfa: pdfa || null, online: online ?? null }),
  /** Which programs can make Word and PowerPoint files here, best first. */
  convertOptions: () => invoke<{ docx: OfficeEngine[]; pptx: OfficeEngine[] }>("convert_options"),
  /** Converts under `sid` (newId()), which convertStop takes to stop it. */
  convertFromPdf: (req: ExportRequest, sid: number, onEvent: (e: { kind: "progress"; done: number; total: number }) => void) => {
    const ch = new Channel<{ kind: "progress"; done: number; total: number }>();
    ch.onmessage = onEvent;
    return invoke<ExportDone>("convert_from_pdf", { req, sid, onEvent: ch });
  },
  convertStop: (sid: number) => invoke<void>("convert_stop", { sid }),
  /** Compares under `sid` (newId()), which compareStop takes to stop it. */
  compareRun: (a: CompareSideReq, b: CompareSideReq, options: CompareOptions, sid: number, onEvent: (e: CompareEvent) => void) => {
    const ch = new Channel<CompareEvent>();
    ch.onmessage = onEvent;
    return invoke<CompareOutcome>("compare_run", { a, b, options, sid, onEvent: ch });
  },
  compareStop: (sid: number) => invoke<void>("compare_stop", { sid }),
  /** Font families installed in Windows. */
  fontsInstalled: () => invoke<string[]>("fonts_installed"),
  /** Font files the user added (kept in Paginaut's data folder). */
  fontsUser: () => invoke<{ name: string; file: string }[]>("fonts_user"),
  fontAdd: (path: string) => invoke<{ name: string; file: string }>("font_add", { path }),
  fontBytes: (file: string) => invoke<ArrayBuffer>("font_bytes", { file }),
  fontRemove: (file: string) => invoke<void>("font_remove", { file }),
  skinSet: (jpeg: string) => invoke<string>("skin_set", { jpeg }),
  skinBytes: (file: string) => invoke<ArrayBuffer>("skin_bytes", { file }),
  skinClear: () => invoke<void>("skin_clear"),
  ttsVoices: () => invoke<import("./speech").Voice[]>("tts_voices"),
  /** [u32 length of the words' JSON][the words' JSON][WAV]. */
  ttsSpeak: (text: string, voice: string, rate: number) => invoke<ArrayBuffer>("tts_speak", { text, voice, rate }),
  defaultAppsStatus: () => invoke<DefaultApps>("default_apps_status"),
  defaultAppsSet: (kinds: string[]) => invoke<DefaultApps>("default_apps_set", { kinds }),
  defaultAppsOpen: () => invoke<void>("default_apps_open"),
  updateCheck: () => invoke<UpdateChecked>("update_check"),
  updateInstall: (onEvent: (e: { kind: "progress"; done: number; total: number }) => void) => {
    const ch = new Channel<{ kind: "progress"; done: number; total: number }>();
    ch.onmessage = onEvent;
    // Downloads and checks the installer; updateRun starts it.
    return invoke<void>("update_install", { onEvent: ch });
  },
  // "quit": Paginaut is closing and the installer starts the new one. "installed" (Linux): in place, used after a
  // restart (updateRestart). "handed": the system's software installer took it over.
  updateRun: () => invoke<"quit" | "installed" | "handed">("update_run"),
  // False: another window has unsaved changes, and nothing happened.
  updateRestart: () => invoke<boolean>("update_restart"),
  updateStop: () => invoke<void>("update_stop"),
  /** Windows' speech settings (more voices are added there). */
  speechSettingsOpen: () => invoke<void>("speech_settings_open"),
  /** `encoding`: set when the file isn't UTF-8 (it's then shown, not written back); `bom`: it starts with a byte order mark. */
  markdownRead: (path: string) => invoke<{ text: string; bom: boolean; encoding: string | null }>("markdown_read", { path }),
  /** The Markdown file at `path` shown from `text` (a new document; pictures from its folder). */
  markdownPreview: (path: string, text: string) => invoke<DocInfo>("markdown_preview", { path, text }),
  markdownSave: (path: string, text: string, bom = false) => invoke<void>("markdown_save", { path, text, bom }),
  /** Opens a file Paginaut made in its usual program. */
  openPath: (path: string) => invoke<void>("open_path", { path }),
  /** Windows' print dialog, then the pages (file index and extra turn, as shown); `current` indexes `pages`. */
  /** Resolves with the pages printed, or null when the dialog was cancelled. */
  print: (doc: number, name: string, pages: { page: number; rot: number }[], current: number, onEvent: (e: PrintEvent) => void) => {
    const ch = new Channel<PrintEvent>();
    ch.onmessage = onEvent;
    return invoke<number | null>("print_doc", { doc, name, pages, current, onEvent: ch });
  },
  printStop: () => invoke<void>("print_stop"),
  /** Writes storage.json in the app's data folder, the mirror of the page's storage (`{"saved", "items"}`, see store.ts). */
  storageWrite: (json: string) => invoke<void>("storage_write", { json }),
  piperVoices: () => invoke<import("./speech").PiperVoice[]>("piper_voices"),
  piperDownload: (id: string, onEvent: (e: { kind: "progress"; done: number; total: number }) => void) => {
    const ch = new Channel<{ kind: "progress"; done: number; total: number }>();
    ch.onmessage = onEvent;
    return invoke<void>("piper_download", { id, onEvent: ch });
  },
  piperDownloadStop: (id: string) => invoke<void>("piper_download_stop", { id }),
  piperDelete: (id: string) => invoke<void>("piper_delete", { id }),
  /** A voice's sample recording (MP3). */
  piperSample: (id: string) => invoke<ArrayBuffer>("piper_sample", { id }),
  ocrLanguages: () => invoke<import("./ocr").OcrLang[]>("ocr_languages"),
  ocrDownload: (code: string, quality: string, onEvent: (e: { kind: "progress"; done: number; total: number }) => void) => {
    const ch = new Channel<{ kind: "progress"; done: number; total: number }>();
    ch.onmessage = onEvent;
    return invoke<void>("ocr_download", { code, quality, onEvent: ch });
  },
  ocrDownloadStop: (code: string, quality: string) => invoke<void>("ocr_download_stop", { code, quality }),
  ocrDelete: (code: string, quality: string) => invoke<void>("ocr_delete", { code, quality }),
  ocrCheck: (doc: number) => invoke<{ sampled: number; scans: number }>("ocr_check", { doc }),
  /** Recognises `pages` (indices in the file); cancelling `sid` stops it and keeps what was read. */
  /** With `replace`, pages Paginaut recognised before are read again and their text replaced. */
  ocrRun: (doc: number, pages: number[], langs: string[], quality: string, replace: boolean, sid: number, onEvent: (e: OcrEvent) => void) => {
    const ch = new Channel<OcrEvent>();
    ch.onmessage = onEvent;
    return invoke<void>("ocr_run", { doc, pages, langs, quality, replace, sid, onEvent: ch });
  },
  /** Pages carrying text Paginaut recognised. */
  ocrLayers: (doc: number) => invoke<number>("ocr_layers", { doc }),
  ocrRemove: (doc: number) => invoke<{ pages: number; dirty: boolean }>("ocr_remove", { doc }),
  cancel: (ids: number[]) => (ids.length ? invoke<void>("cancel", { ids }) : Promise.resolve()),
  systemInfo: () => invoke<SystemInfo>("system_info"),
  /** What this window starts with: files to open, or a tab moved from another window (windows.ts). */
  windowStart: () => invoke<{ files: string[]; tab: unknown | null }>("window_start"),
  /** Opens a new window (with a tab moved into it; where the mouse is, for a tab dropped there). */
  windowNew: (tab: unknown | null, atCursor: boolean) => invoke<string>("window_new", { tab, atCursor }),
  /** The other windows, by title. */
  windowList: () => invoke<{ label: string; title: string }[]>("window_list"),
  /** Moves a tab into another window (`atX`: where along its strip it was dropped). */
  tabSend: (label: string, tab: unknown, atX: number | null) => invoke<void>("tab_send", { label, tab, atX }),
  /** The other window whose tab strip is under the mouse, what it's called, and where across it. */
  windowAt: () => invoke<{ label: string; title: string; x: number } | null>("window_at"),
  /** The window's title (its document), what other windows call it, its files, and whether it has unsaved changes. */
  windowReport: (title: string, summary: string, paths: string[], dirty: boolean) => invoke<void>("window_report", { title, summary, paths, dirty }),
  /** Book mode puts this window in full screen (or has taken it out again): not how it opens next time. */
  windowBook: (on: boolean) => invoke<void>("window_book", { on }),
  /** The other window that has `path` open, if one has. */
  windowWith: (path: string) => invoke<string | null>("window_with", { path }),
  /** Brings that window forward at its tab for `path`. */
  tabFocus: (label: string, path: string) => invoke<void>("tab_focus", { label, path }),
  /** The dragged tab under the mouse, outside the window too, with what letting go does (colours: panel, text,
   *  accent, text on accent, as RGB). False where the system has none: the page draws its own. */
  dragGhost: (name: string, kind: DropKind, colors: [number, number, number][]) => invoke<boolean>("drag_ghost", { name, kind, colors }),
  dragGhostHide: () => invoke<void>("drag_ghost_hide"),
  /** A tab dragged from here is over window `label`'s tabs at `x` (null: it left): that window shows where. */
  tabHover: (label: string, x: number | null) => invoke<void>("tab_hover", { label, x }),
  /** Exit Paginaut: every window closes, each asking about its own unsaved changes. */
  quitAll: () => invoke<void>("quit_all"),
};

/** What letting go of a dragged tab does: move along its tabs, join another window, open a new window. */
export type DropKind = "move" | "join" | "new";

/** This window's number: 0 for the first ("main"), n for "w-n". */
export const windowIndex = Number(/^w-(\d+)$/.exec(getCurrentWindow().label)?.[1] ?? 0);
/**
 * Ids for cancellable requests (renders, searches). Never 0 (reserved for "anonymous"). The windows share the
 * engine, so each counts in its own range (2^32 apart, well inside JavaScript's exact integers).
 */
let nextId = windowIndex * 2 ** 32 + 1;
export const newId = () => nextId++;

/** Base URL of Paginaut's own protocol (Windows and Android serve custom schemes over http://<scheme>.localhost). */
export const PROTOCOL_BASE = /Windows|Android/.test(navigator.userAgent) ? "http://paginaut.localhost" : "paginaut://localhost";
const RENDER_BASE = `${PROTOCOL_BASE}/render`;
/** A shelf book's cover, by its fingerprint (app.rs book_cover). */
export const coverUrl = (fp: string) => `${PROTOCOL_BASE}/cover?f=${fp}`;

export interface RenderParams {
  doc: number;
  page: number;
  scale: number;
  rotate: number;
  clip?: [number, number, number, number];
  /** false: page contents only; true (default): with annotations and fields; "nofields": without fillable fields. */
  extras?: boolean | "nofields";
  id: number;
  prio: number;
}

export interface RenderedBitmap {
  image: ImageData;
  width: number;
  height: number;
}

/** Fetches rendered pixels. Resolves null if the render was cancelled.
 *  Pixels stay as plain ImageData: drawing them with putImageData into CPU
 *  canvases uses far less memory in WebView2 than GPU-backed ImageBitmaps. */
export async function fetchRender(p: RenderParams, signal?: AbortSignal): Promise<RenderedBitmap | null> {
  let url = `${RENDER_BASE}?d=${p.doc}&p=${p.page}&s=${p.scale.toFixed(4)}&r=${p.rotate}&e=${p.extras === false ? 0 : p.extras === "nofields" ? 2 : 1}&id=${p.id}&q=${p.prio}`;
  if (p.clip) url += `&c=${p.clip.map((v) => Math.round(v)).join(",")}`;
  const res = await fetch(url, { signal, cache: "no-store" });
  if (res.status === 204) return null;
  if (!res.ok) throw new Error(await res.text());
  const buf = await res.arrayBuffer();
  const head = new DataView(buf, 0, 8);
  const width = head.getUint32(0, true);
  const height = head.getUint32(4, true);
  const image = new ImageData(new Uint8ClampedArray(buf, 8, width * height * 4), width, height);
  return { image, width, height };
}
