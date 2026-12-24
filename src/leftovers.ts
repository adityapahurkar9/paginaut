// After a redaction: what the check of the rest of the document found, in words (see engine/leftovers.rs).
import type { Leftovers } from "./api";
import { placesOf } from "./hits";

/** What a kind of place is called, one and many. */
const NAMES: Record<string, [string, string]> = {
  tag: ["hidden copy of text", "hidden copies of text"],
  bookmark: ["bookmark", "bookmarks"],
  details: ["document detail", "document details"],
  comment: ["comment", "comments"],
  field: ["form field", "form fields"],
  link: ["link", "links"],
  file: ["attached file's name", "attached files' names"],
  script: ["script", "scripts"],
  other: ["other place", "other places"],
};
const ORDER = Object.keys(NAMES);

export interface LeftGroup {
  kind: string;
  name: string;
  places: { text: string; word: string; page: number | null }[];
}

export interface LeftFound {
  /** Pages as shown (0-based), with the words that are still on them. */
  pages: { view: number; words: string[] }[];
  groups: LeftGroup[];
  /** Pages, as shown, whose text couldn't be read. */
  unread: number[];
  /** The words that were found anywhere, most pages first. */
  words: string[];
}

/** What was found, for the pages as they're shown now: pages deleted from view aren't saved, so they don't count. */
export function leftFound(r: Leftovers, order: number[]): LeftFound {
  const at = placesOf(order);
  const pages = r.pages.filter(([p]) => at.has(p)).map(([p, words]) => ({ view: at.get(p)!, words })).sort((a, b) => a.view - b.view);
  const places = r.places.filter((p) => p.page === null || at.has(p.page));
  const groups: LeftGroup[] = [];
  for (const kind of [...ORDER, ...new Set(places.map((p) => p.kind).filter((k) => !NAMES[k]))]) {
    const list = places.filter((p) => p.kind === kind);
    if (!list.length) continue;
    const [one, many] = NAMES[kind] ?? NAMES.other;
    groups.push({
      kind,
      name: `${list.length} ${list.length === 1 ? one : many}`,
      places: list.map((p) => ({ text: p.text, word: p.word, page: p.page === null ? null : at.get(p.page)! })),
    });
  }
  const count = new Map<string, number>();
  for (const w of [...pages.flatMap((p) => p.words), ...places.map((p) => p.word)]) count.set(w, (count.get(w) ?? 0) + 1);
  return {
    pages,
    groups,
    unread: r.unread.filter((p) => at.has(p)).map((p) => at.get(p)!).sort((a, b) => a - b),
    words: [...count].sort((a, b) => b[1] - a[1]).map(([w]) => w),
  };
}

export const isClean = (f: LeftFound) => !f.pages.length && !f.groups.length && !f.unread.length;

/** "1 bookmark, 2 comments and page 12" */
export function leftText(f: LeftFound): string {
  const list = f.groups.map((g) => g.name);
  if (f.pages.length) list.push(f.pages.length === 1 ? `page ${f.pages[0].view + 1}` : `${f.pages.length} pages`);
  return list.length > 1 ? `${list.slice(0, -1).join(", ")} and ${list[list.length - 1]}` : (list[0] ?? "");
}

/** What the message after removing says of the rest of the document. `looked`: how many words and phrases were looked for. */
export function leftToast(f: LeftFound | null, looked: number, more: boolean): string {
  if (!looked) return "no words to look for elsewhere in the file";
  if (!f) return "the rest of the file couldn't be checked";
  if (f.pages.length || f.groups.length) return `the same words are still in ${leftText(f)}: see the Redact pane`;
  if (f.unread.length) return `not found elsewhere, but ${f.unread.length === 1 ? "1 page" : `${f.unread.length} pages`} couldn't be read`;
  return `${more ? `the first ${looked} words and phrases` : "the words"} weren't found elsewhere (pictures and attached files aren't read)`;
}
