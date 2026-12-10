// Android's side (PaginautPlugin.kt, through src-tauri/src/mobile.rs): files, sharing, printing, system bars.
import { invoke as call, type InvokeArgs } from "@tauri-apps/api/core";
import { appCacheDir } from "@tauri-apps/api/path";
import { api } from "../api";
import { logFailure } from "../errors";
import type { BookMeta, ShelfItem } from "./shelf";

/** A document ready for the engine; empty when nothing was picked or sent. */
export interface Picked {
  path?: string;
  name?: string;
  /** Where it came from (content://…, or a path the shelf found), to open it again. */
  uri?: string;
  /** Read in place (or copied for this visit): let go once it closes. */
  inPlace?: boolean;
  /** Its source can be opened again whenever (picked here, in a shelf folder, a path with all-files access). */
  lasting?: boolean;
  /** `path` is a copy kept in the cache. */
  kept?: boolean;
  /** Its contents' fingerprint ("" if it couldn't be read). */
  fp?: string;
  /** (takeIntent, nothing sent) The app was brought back after Android ended it in the background. */
  restored?: boolean;
}

/** What the app keeps and can reach. */
export interface Storage {
  /** Copies of files lent by other apps: when each was last opened (ms). */
  copies: { path: string; name: string; size: number; at: number }[];
  /** Files picked in Paginaut (it can open them again). */
  picked: string[];
  /** Folders chosen for the shelf. */
  folders: { uri: string; name: string }[];
  /** Books picked one by one for the shelf ("Search and pick books"). */
  shelfPicked: number;
  allFiles: boolean;
}

/** Android's commands whose failures you see on screen (a file that couldn't be opened, shared or printed): they go to
 *  the error log as well, like the engine's (api.ts LOGGED). */
const LOGGED = new Set(["pick_file", "take_intent", "reopen", "share", "share_text", "share_report", "print", "pick_books", "add_folder"]);

function invoke<T>(cmd: string, args?: InvokeArgs): Promise<T> {
  const p = call<T>(cmd, args);
  return LOGGED.has(cmd) ? p.catch((e) => { logFailure(cmd, e); throw e; }) : p;
}

export const native = {
  pickFile: () => invoke<Picked>("pick_file"),
  /** A file another app sent ("Open with", Share), once. */
  takeIntent: () => invoke<Picked>("take_intent"),
  reopen: (uri: string) => invoke<Picked>("reopen", { uri }),
  /** `reopen` for reading in the background (the shelf's covers): a book that won't open is expected there, and
   *  isn't logged (it would fill the log, and its limit, with errors nobody saw). */
  reopenQuiet: (uri: string) => call<Picked>("reopen", { uri }),
  /** `source`: where it came from, shared instead when the file is read in place. */
  share: (path: string, source?: string) => invoke<void>("share", { path, source }),
  /** Lets go of a file read in place once its document has closed. */
  release: (path: string) => invoke<void>("release", { path }).catch(() => {}),
  shareText: (text: string) => invoke<void>("share_text", { text }),
  /** Report a problem (report.rs): the phone's details, the error log, sharing it as a text file, clearing it. */
  deviceDetails: () => invoke<[string, string][]>("device_details"),
  errorLog: () => invoke<string>("error_log"),
  clearErrorLog: () => invoke<void>("error_log_clear"),
  shareReport: (text: string) => invoke<void>("share_report", { text }),
  /** Android's print dialog; documents other than PDFs are written as a PDF first. */
  print: (doc: number, path: string, title: string, pdf: boolean) => invoke<void>("print", { doc, path, title, pdf }),
  setBars: (dark: boolean, immersive: boolean) => invoke<void>("set_bars", { dark, immersive }).catch(() => {}),
  /** Hide from screenshots: Android's secure window, on or off (remembered for the next start). */
  setSecure: (on: boolean) => invoke<void>("set_secure", { on }).catch(() => {}),
  storage: () => invoke<Storage>("storage"),
  /** Deletes these copies from the cache. */
  dropCopies: (paths: string[]) => invoke<void>("drop_copies", { paths }).catch(() => {}),
  /** Asks for a folder for the shelf (empty if none was chosen). */
  addFolder: () => invoke<{ uri?: string; name?: string }>("add_folder"),
  removeFolder: (uri: string) => invoke<void>("remove_folder", { uri }),
  /** Android's picker, e-books and comics only: the books picked join the shelf. */
  pickBooks: () => invoke<{ added: number; already: number; notBooks: number; noRoom: number }>("pick_books"),
  /** Takes the picked books off the shelf (those in `keep`, files in Recent, still open from there). */
  forgetPicked: (keep: string[]) => invoke<void>("forget_picked", { keep }),
  /** Shows where "All files access" is turned on or off. */
  allFilesAccess: () => invoke<void>("all_files_access"),
  scanBooks: () => invoke<{ items: ShelfItem[] }>("scan_books"),
  /** Title, author and pages of a book, and its cover made (by its fingerprint). */
  bookCover: (path: string, fp: string) => invoke<BookMeta>("book_cover", { path, fp }),
  /** What the page must keep clear of (bars, camera cutout, keyboard), in CSS px. */
  safeArea: () => invoke<{ top: number; right: number; bottom: number; left: number }>("safe_area"),
};

/** A repaired e-book (DocInfo.repaired) saved as a PDF or a flowing EPUB, handed on through the share sheet
 *  ("Save to Files", Drive…): only the cache's docs folder can be shared; the copy goes with the cache. */
export async function shareRepaired(doc: number, name: string, pdf: boolean) {
  const stem = name.replace(/\.[^.]+$/, "");
  const out = `${await appCacheDir()}/docs/repaired-${Date.now()}/${pdf ? `${stem}.pdf` : `${stem} (repaired).epub`}`;
  await api.saveRepaired(doc, out, pdf);
  await native.share(out);
}
