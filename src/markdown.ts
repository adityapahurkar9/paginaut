// Markdown files: editing the source in the Markdown pane (right side), the pages following as you type, and
// saving back to the .md file. (MuPDF lays Markdown out; the pages are made again from the text.)
import { signal } from "@preact/signals";
import { api, type DocInfo } from "./api";
import { adoptSaved, setSaveOverride } from "./pages";
import { openPane, pane, togglePane } from "./panes";
import { save as saveDialog } from "@tauri-apps/plugin-dialog";
import { baseName, isMarkdown, openFiles, showToast, tabs, type Tab } from "./store";

export { isMarkdown };

/** The source being edited, per tab: the text now and as last saved, whether the file starts with a byte order
 *  mark (kept on saving), and for a file that isn't UTF-8 its encoding: such a file is read-only here. */
interface MdSource {
  text: string;
  saved: string;
  timer: number;
  showing: number;
  bom: boolean;
  encoding: string | null;
  /** The text the pages were made from. */
  shown: string;
  /** The write to the file under way, or done. */
  writing: Promise<unknown>;
}
const fresh = (c: MdCarried, shown: string): MdSource => ({ ...c, timer: 0, showing: 0, shown, writing: Promise.resolve() });
const sources = new Map<string, MdSource>();

/** A source as it travels with its tab to another window (windows.ts). */
export type MdCarried = Pick<MdSource, "text" | "saved" | "bom" | "encoding">;

/** The tab's source for a move to another window, if it has one. */
export function packMdSource(tab: Tab): MdCarried | null {
  const s = sources.get(tab.key);
  return s ? { text: s.text, saved: s.saved, bom: s.bom, encoding: s.encoding } : null;
}

/** Takes up the source of a tab that came from another window: what was typed there and not yet saved comes
 *  along (read from disk again it would be lost, with the tab still marked as changed). */
export function adoptMdSource(tab: Tab, c: MdCarried) {
  // (Which text the pages are from isn't known here: the saved one at least, or they're made again.)
  sources.set(tab.key, fresh(c, c.saved));
  mdLoaded.value++;
  if (c.text !== c.saved) {
    tab.docChanged.value = true;
    // The pages may be from before the last letters typed.
    const s = sources.get(tab.key)!;
    s.timer = window.setTimeout(() => void refresh(tab), 450);
  }
}

export function mdSource(tab: Tab) {
  return sources.get(tab.key) ?? null;
}

/** Reads the tab's Markdown source (once); false if it couldn't be read. */
export async function loadMdSource(tab: Tab): Promise<boolean> {
  if (sources.has(tab.key)) return true;
  try {
    const f = await api.markdownRead(tab.path);
    if (!sources.has(tab.key)) sources.set(tab.key, fresh({ text: f.text, saved: f.text, bom: f.bom, encoding: f.encoding }, f.text));
    mdLoaded.value++;
    return true;
  } catch (e) {
    showToast(String(e), 5000);
    return false;
  }
}
/** Bumped when a source is read, for the pane to show it. */
export const mdLoaded = signal(0);

export async function openMdPane(tab: Tab) {
  if (isMarkdown(tab.path) && (await loadMdSource(tab))) openPane("markdown");
}

export function toggleMdPane(tab: Tab) {
  if (pane.value === "markdown") togglePane("markdown");
  else void openMdPane(tab);
}

/** The text changed: the pages follow after a short pause. */
export function mdInput(tab: Tab, text: string) {
  const s = sources.get(tab.key);
  if (!s || s.encoding) return;
  s.text = text;
  tab.docChanged.value = text !== s.saved;
  clearTimeout(s.timer);
  s.timer = window.setTimeout(() => void refresh(tab), 450);
}

/** Makes the pages again from the text. False: they couldn't be, or aren't of the latest text. */
async function refresh(tab: Tab): Promise<boolean> {
  const s = sources.get(tab.key);
  if (!s || !tab.info.value) return false;
  clearTimeout(s.timer);
  s.timer = 0;
  const n = ++s.showing;
  // The tab was closed (or went to another window) while the pages were being made: nobody shows them.
  const gone = () => sources.get(tab.key) !== s || !tabs.value.includes(tab);
  const text = s.text;
  let next: DocInfo | null = null;
  try {
    next = await api.markdownPreview(tab.path, text);
    // Typing on while this was made: a newer one is coming.
    if (n === s.showing && !gone()) {
      const old = tab.info.value;
      await adoptSaved(tab, next, tab.viewer?.viewState().page);
      if (!gone()) {
        next = null;
        void api.close(old.docId).catch(() => {});
        s.shown = text;
        tab.docChanged.value = s.text !== s.saved;
        return s.text === text;
      }
      // (Gone in the last moment: the old document was closed with the tab, or is the other window's now.)
    }
  } catch (e) {
    if (!gone()) showToast(`Couldn't show the Markdown: ${e}`, 4000);
  }
  // Made, and shown nowhere.
  if (next) void api.close(next.docId).catch(() => {});
  return false;
}

/** The pages show the latest text: for a PDF made of them. */
async function upToDate(tab: Tab): Promise<boolean> {
  const s = sources.get(tab.key);
  // (Typing on meanwhile makes it start again.)
  for (let i = 0; s && s.shown !== s.text && i < 5; i++) await refresh(tab);
  return !s || s.shown === s.text;
}

/** Saves the source to the .md file. False when it couldn't be, or there's newer text by now that isn't in it. */
export async function saveMarkdown(tab: Tab): Promise<boolean> {
  const s = sources.get(tab.key);
  if (!s || s.encoding) return true;
  // One write at a time, or an older text could be the last one written.
  const write = s.writing.then(async () => {
    const text = s.text;
    if (text === s.saved) return true;
    try {
      await api.markdownSave(tab.path, text, s.bom);
      s.saved = text;
      tab.docChanged.value = s.text !== text;
      showToast(`Saved ${tab.name}`);
      return s.text === text;
    } catch (e) {
      showToast(String(e), 5000);
      return false;
    }
  });
  s.writing = write;
  return write;
}

/** A file that isn't UTF-8 is read-only here: this writes its text as a new UTF-8 file and opens that to edit. */
export async function saveUtf8Copy(tab: Tab) {
  const s = sources.get(tab.key);
  if (!s) return;
  const stem = baseName(tab.path).replace(/\.[^.]+$/, "");
  const target = await saveDialog({
    title: "Save a UTF-8 copy",
    defaultPath: tab.path.replace(/[^\\/]+$/, `${stem} (UTF-8).md`),
    filters: [{ name: "Markdown", extensions: ["md"] }],
  });
  if (!target) return;
  try {
    await api.markdownSave(target, s.text, false);
    void openFiles([target]);
  } catch (e) {
    showToast(String(e), 5000);
  }
}

// A closed tab's source goes with it.
tabs.subscribe((list) => {
  for (const [key, s] of sources) {
    if (!list.some((t) => t.key === key)) {
      clearTimeout(s.timer);
      sources.delete(key);
    }
  }
});

// Save (Ctrl+S, closing the tab) writes the .md file when its source was edited. Save a copy makes a PDF of the text as
// it is now, and leaves the tab on the .md file, with what isn't saved in it still to save.
setSaveOverride(async (tab, saveAs) => {
  const s = sources.get(tab.key);
  if (!s || s.encoding) return null;
  if (saveAs) return (await upToDate(tab)) ? null : false;
  return s.text === s.saved ? null : saveMarkdown(tab);
});
