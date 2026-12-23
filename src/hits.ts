// Search results in the order pages are shown. The engine finds pages by their place in the file; moved and deleted
// pages (not saved yet) are only the app's, so what's counted and stepped through goes by where a page is shown.

/** Where each page of the file is shown (its first place, if it's there twice); deleted ones aren't in it. */
export function placesOf(order: number[]): Map<number, number> {
  const at = new Map<number, number>();
  order.forEach((src, view) => at.has(src) || at.set(src, view));
  return at;
}

/** The pages (of the file) that have hits and are shown, in the order they're shown. */
export function shownPages(hits: Map<number, unknown[]>, at: Map<number, number>): number[] {
  return [...hits.keys()].filter((p) => at.has(p) && hits.get(p)!.length).sort((a, b) => at.get(a)! - at.get(b)!);
}

/** The first of `pages` (as shownPages gives them) shown at `view` or after it, or else the first of all. */
export function fromView(pages: number[], at: Map<number, number>, view: number): number | undefined {
  return pages.find((p) => at.get(p)! >= view) ?? pages[0];
}

/** How many pages from `view` on (as shown, wrapping round) are all searched, counting on from `known`. */
export function searchedFrom(scanned: ArrayLike<number>, order: number[], view: number, known: number): number {
  while (known < order.length && scanned[order[(view + known) % order.length]]) known++;
  return known;
}

/** Hits on pages that are shown. */
export function onShown<T>(hits: Map<number, T[]>, order: number[]): Map<number, T[]> {
  const shown = new Set(order);
  return new Map([...hits].filter(([p]) => shown.has(p)));
}

/** What a search for things to redact came to. Pages it couldn't look at are said even when nothing was found: taken for
 *  "there's nothing there", what's on them would stay in the file. `unchecked`: possible matches were listed apart. */
export function foundText(r: { count: number; pages: number; limited: boolean; partial: boolean; unchecked: boolean }): string {
  const left = [r.limited ? "it stopped at the limit" : "", r.partial ? "some pages couldn't be searched with this pattern" : ""].filter(Boolean).join(", and ");
  if (r.count) return `${r.count} found on ${r.pages} ${r.pages === 1 ? "page" : "pages"}${left ? `, but ${left}` : ""}`;
  const none = r.unchecked ? "Nothing certain found" : "Nothing found";
  return left ? `${none}, but ${left}: look through the pages yourself.` : `${none}.`;
}
