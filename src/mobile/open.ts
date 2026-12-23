// Opening and closing documents, and remembering where you were in them.
import { signal } from "@preact/signals";
import { api, type DocInfo } from "../api";
import { releaseAnalysis } from "./flow";
import { native, type Picked } from "./native";
import { stopReading } from "./speech";
import { back, pushLayer } from "./nav";
import { findRecord, openedRecord, recordById, tidyCache, unlist, updateRecord, type ReadRecord } from "./records";
import { busy, chrome, doc, errorText, isTablet, layout, mode, page, say, searching, sheet } from "./state";

/** A password asked for: the file's name, and how to answer (null: cancelled). */
export const passwordAsk = signal<{ name: string; wrong: boolean; answer: (pw: string | null) => void } | null>(null);

function askPassword(name: string, wrong: boolean) {
  return new Promise<string | null>((resolve) => {
    passwordAsk.value = {
      name,
      wrong,
      answer: (pw) => {
        passwordAsk.value = null;
        resolve(pw);
      },
    };
  });
}

/** Where to save the reading position (set by the reader: the viewer's own state, or the reflowed text's page). */
export let positionOf: () => { page: number; frac: number } = () => ({ page: page.value, frac: 0 });
export function setPositionSource(f: () => { page: number; frac: number }) {
  positionOf = f;
}

const EBOOKS = ["epub", "mobi", "fb2", "fbz"];
const COMICS = ["cbz", "cbr", "cbt"];

const kind = (info: DocInfo, name: string) => (info.isPdf ? "PDF" : (name.split(".").pop() ?? info.format).toUpperCase());

/** Opens a file Android handed over (picked, sent, from Recent or the shelf). False if it couldn't be opened
 *  (`quiet`: without saying so). */
export async function openPicked(p: Picked, quiet = false): Promise<boolean> {
  if (!p.path) return false;
  const name = p.name ?? p.path.split("/").pop() ?? "Document";
  const uri = p.uri ?? p.path;
  busy.value = "Opening…";
  let info: DocInfo;
  // A file read in place is held by Android until it's let go: also when it doesn't get as far as being shown
  // (it couldn't be opened, its password was cancelled), as closeCurrent does for one that was.
  const path = p.path;
  const letGo = (docId?: number) =>
    void (docId === undefined ? Promise.resolve() : api.close(docId).catch(() => {})).then(() => {
      if (p.inPlace) void native.release(path);
    });
  try {
    info = await api.open(p.path);
  } catch (e) {
    busy.value = null;
    letGo();
    if (!quiet) say(`Couldn't open ${name}: ${errorText(e)}`);
    return false;
  }
  busy.value = null;
  if (info.needsPassword) {
    let wrong = false;
    for (;;) {
      const pw = await askPassword(name, wrong);
      if (pw === null) {
        letGo(info.docId);
        return true;
      }
      let unlocked: DocInfo | null;
      try {
        unlocked = await api.unlock(info.docId, pw);
      } catch (e) {
        // Not a wrong password: the file couldn't be read (the reading engine stopped, say).
        letGo(info.docId);
        say(`Couldn't open ${name}: ${errorText(e)}`);
        return false;
      }
      if (unlocked) {
        info = unlocked;
        break;
      }
      wrong = true;
    }
  }
  const wasOpen = !!doc.value;
  closeCurrent();
  // Known by its contents, wherever it came from this time (or as an edited copy of one read before).
  const at = findRecord({ fp: p.fp ?? "", uri, name, pages: info.pageCount, title: info.title });
  page.value = at ? Math.min(at.page, info.pageCount - 1) : 0;
  // Opened before: as it was read. New: e-books as a book (their text as pages you turn), comics as
  // pages turned one by one (two side by side on a tablet held sideways), everything else one page
  // at a time.
  const ext = name.split(".").pop()?.toLowerCase() ?? "";
  const ebook = info.reflowable && EBOOKS.includes(ext);
  const comic = COMICS.includes(ext);
  mode.value = at?.mode ?? (ebook ? "book" : "pages");
  layout.value = at?.layout ?? (comic && isTablet ? "double" : "paged");
  chrome.value = true;
  startPosition = at ? { page: page.value, frac: at.frac } : { page: 0, frac: 0 };
  // Remembered even when it can't be opened from Recent (a big file lent once): where you were
  // comes back when it's sent again.
  const rec = openedRecord(at, {
    uri,
    fp: p.fp ?? "",
    copy: p.kept ? p.path : "",
    lasting: !!p.lasting,
    name,
    title: info.title,
    format: kind(info, name),
    pages: info.pageCount,
    page: page.value,
    frac: startPosition.frac,
    mode: mode.value,
    layout: layout.value,
    at: Date.now(),
  });
  doc.value = { info, name, uri, path: p.path, rec, inPlace: p.inPlace };
  remember(OPEN_NOW, rec);
  // A new copy may take the cache over its size.
  if (p.kept) void tidyCache(p.path);
  // One history entry for the reader, replaced (not stacked) when another file opens from it.
  if (!wasOpen) pushLayer(closeCurrent);
  return true;
}

/** The record of the document open now, kept so it comes back when Android ends the app in the background. */
const OPEN_NOW = "paginaut.m.openNow";
function remember(key: string, value: string | null) {
  try {
    if (value === null) localStorage.removeItem(key);
    else localStorage.setItem(key, value);
  } catch {
    // Storage full or refused: only the reopening after a restart is lost.
  }
}

/** The place a document opened at (the viewer reads it once it's laid out). */
export let startPosition = { page: 0, frac: 0 };

/** Saves where you are in the open document (on page turns, leaving, and when the app goes to the background). */
export function savePosition() {
  const d = doc.value;
  if (!d) return;
  const pos = positionOf();
  updateRecord(d.rec, { page: pos.page, frac: pos.frac, mode: mode.value, layout: layout.value, at: Date.now() });
}

/** Closes the open document (the reader's history entry is taken off by whoever asked). */
export function closeCurrent() {
  const d = doc.value;
  if (!d) return;
  savePosition();
  stopReading();
  releaseAnalysis(d.info.docId);
  doc.value = null;
  remember(OPEN_NOW, null);
  sheet.value = null;
  searching.value = false;
  void api
    .close(d.info.docId)
    .catch(() => {})
    .then(() => {
      if (d.inPlace) void native.release(d.path);
    });
}

/** The reader's back arrow. */
export function leaveReader() {
  back();
}

export async function pickAndOpen() {
  try {
    const p = await native.pickFile();
    if (p.path) await openPicked(p);
  } catch (e) {
    say(errorText(e));
  }
}

/** `quiet`: if it can't be opened, the library stays as it is, unexplained (bringing the app back). */
export async function openRecent(r: ReadRecord, quiet = false) {
  busy.value = "Opening…";
  try {
    const p = await native.reopen(r.uris[0]);
    busy.value = null;
    await openPicked(p, quiet);
  } catch (e) {
    busy.value = null;
    // The source is gone or no longer readable: the cached copy may still be there.
    if (r.copy && (await openPicked({ path: r.copy, name: r.name, uri: r.uris[0], kept: true, fp: r.fp }, true))) return;
    const msg = errorText(e);
    if (quiet) return;
    say(msg);
    // Gone, or no longer Paginaut's to open (PaginautPlugin.copyThenResolve): off Recent. Where you
    // were is kept, for when the file comes back. (Not when bringing the app back: nothing was asked, nothing said.)
    if (/isn't there any more|can no longer open/.test(msg) && recordById(r.id)) unlist(r.id);
  }
}

/** The first check since the page started (it says whether Android brought the app back). */
let firstCheck = true;

/** Files sent by other apps: at start, and whenever the app comes back to the front. */
export async function checkIntent() {
  const first = firstCheck;
  firstCheck = false;
  // A sent file can take seconds to arrive (its app's provider still starting): said, rather than the shelf
  // showing as if nothing was sent. (Not for an answer that comes at once: nothing sent.)
  // Its own notice only: coming back to a file already being opened, that one's stays.
  let said = false;
  const slow = window.setTimeout(() => {
    if (busy.value) return;
    said = true;
    busy.value = "Opening…";
  }, 300);
  const answered = () => {
    window.clearTimeout(slow);
    if (said) busy.value = null;
  };
  try {
    const p = await native.takeIntent();
    answered();
    // A fresh start (not brought back): what was open last time was closed by Android or by swiping Paginaut
    // away, not left open now, so a later restore mustn't bring it back.
    if (first && !p.restored) remember(OPEN_NOW, null);
    if (p.path) await openPicked(p);
    else if (p.restored) {
      // Android ended the app in the background and it's back: the file another app lent it then can't be read
      // again from there, so what was open opens from Recent (its kept copy, where it was), as if never closed.
      const id = localStorage.getItem(OPEN_NOW);
      const r = id ? recordById(id) : undefined;
      remember(OPEN_NOW, null);
      if (r && !doc.value) await openRecent(r, true);
    }
  } catch (e) {
    answered();
    if (first) remember(OPEN_NOW, null);
    say(errorText(e));
  }
}
