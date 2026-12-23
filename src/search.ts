// Document search state. Results stream in per page, out of order (pages are
// searched in parallel), so hits are kept per page plus a sorted page list,
// updated in place — never rebuilt as one big list on each update.
import { signal } from "@preact/signals";
import { api, newId } from "./api";
import { storeItem, type Tab } from "./store";
import { sourceCount } from "./edits";
import { fromView, placesOf, searchedFrom, shownPages } from "./hits";
import { engineSearch } from "./words";

/** Search options shared by the find bar and the command palette (remembered). */
export interface SearchOpts {
  matchCase: boolean;
  wholeWord: boolean;
  regex: boolean;
}

function loadOpts(): SearchOpts {
  try {
    return { matchCase: false, wholeWord: false, regex: false, ...JSON.parse(localStorage.getItem("paginaut.searchOpts") || "{}") };
  } catch {
    return { matchCase: false, wholeWord: false, regex: false };
  }
}
export const searchOpts = signal<SearchOpts>(loadOpts());
export function setSearchOpts(patch: Partial<SearchOpts>) {
  searchOpts.value = { ...searchOpts.value, ...patch };
  storeItem("paginaut.searchOpts", JSON.stringify(searchOpts.value));
}

export interface HitRef {
  page: number;
  index: number;
}

export interface SearchState {
  query: string;
  sid: number;
  /** Page (of the file) → hits on that page; each hit is flat quad coordinates (8 per quad). Deleted pages' too: undo
   *  brings them back. */
  hits: Map<number, number[][]>;
  /** Where each page of the file is shown (deleted ones aren't in it). */
  places: Map<number, number>;
  /** Pages of the file that have hits and are shown, in the order they're shown. */
  pages: number[];
  /** Page → text of the line around each hit (only when snippets were requested). */
  snippets: Map<number, string[]>;
  /** Hits on the pages shown. */
  total: number;
  error: string | null;
  active: HitRef | null;
  done: boolean;
  /** Stopped early because the pattern matched too much. */
  limited: boolean;
  /** True once the user steps through results; until then the first hit after the start page wins. */
  stepped: boolean;
  /** The page in view when the search began, by where it's shown. */
  startPage: number;
  /** Pages of the file searched so far, and how many pages from startPage onwards (as shown, wrapping) are all searched. */
  scanned: Uint8Array;
  frontier: number;
  /** Asked for the text around each hit. */
  wantSnippets: boolean;
}

/** 0-based position of a hit among all hits (for "3 of 57"). */
export function ordinal(s: SearchState, h: HitRef | null): number {
  if (!h) return -1;
  let n = 0;
  for (const p of s.pages) {
    if (p === h.page) return n + h.index;
    n += s.hits.get(p)!.length;
  }
  return -1;
}

function firstAtOrAfter(s: SearchState, page: number): HitRef | null {
  const p = fromView(s.pages, s.places, page);
  return p === undefined ? null : { page: p, index: 0 };
}

export function step(s: SearchState, dir: 1 | -1): HitRef | null {
  const a = s.active;
  if (!a || !s.pages.length) return firstAtOrAfter(s, s.startPage);
  const n = s.hits.get(a.page)?.length ?? 0;
  const i = a.index + dir;
  if (i >= 0 && i < n) return { page: a.page, index: i };
  const k = s.pages.indexOf(a.page);
  const next = s.pages[(k + dir + s.pages.length) % s.pages.length];
  return { page: next, index: dir > 0 ? 0 : s.hits.get(next)!.length - 1 };
}

/** Adds a page to those with hits, in the order they're shown. */
function insertShown(s: SearchState, page: number) {
  const v = s.places.get(page)!;
  let lo = 0, hi = s.pages.length;
  while (lo < hi) {
    const mid = (lo + hi) >> 1;
    if (s.places.get(s.pages[mid])! < v) lo = mid + 1;
    else hi = mid;
  }
  s.pages.splice(lo, 0, page);
}

const shownOrder = (tab: Tab) => tab.edits.value?.order ?? Array.from({ length: tab.info.value?.pageCount ?? 0 }, (_, i) => i);

/** Pages were moved, deleted or brought back: the results go by how they're shown now. */
export function pagesMoved(tab: Tab) {
  const s = tab.search.value;
  if (!s) return;
  const places = placesOf(shownOrder(tab));
  if (places.size === s.places.size && [...places].every(([p, v]) => s.places.get(p) === v)) return;
  const pages = shownPages(s.hits, places);
  const next: SearchState = {
    ...s, places, pages, total: pages.reduce((n, p) => n + s.hits.get(p)!.length, 0),
    active: s.active && places.has(s.active.page) ? s.active : null, frontier: 0,
  };
  tab.search.value = next;
  tab.viewer?.setSearchHits(next.hits, next.active);
}

/** The document is another one now (saved with its pages moved, made again from its Markdown): looked for there, and
 *  nothing scrolled. */
export function searchAgain(tab: Tab) {
  const s = tab.search.value;
  if (s) runSearch(tab, s.query, () => {}, () => {}, { snippets: s.wantSnippets, delay: 0 });
}

/** Each tab's wait for a pause in typing (one for all would let another tab's Find drop this tab's search). */
const timers = new WeakMap<Tab, number>();

/** Starts (after a short typing pause) a new search in `tab`, replacing any running one. */
export function runSearch(
  tab: Tab,
  query: string,
  onFirstReveal: (tab: Tab) => void,
  onError: (e: unknown) => void,
  extra: { snippets?: boolean; delay?: number } = {},
) {
  clearTimeout(timers.get(tab));
  const prev = tab.search.value;
  if (prev) api.cancel([prev.sid]).catch(() => {});
  const info = tab.info.value;
  const q = query.trim();
  if (!info || !q) {
    tab.search.value = null;
    tab.viewer?.setSearchHits(new Map(), null);
    return;
  }
  const timer = window.setTimeout(() => {
    const info = tab.info.value;
    if (!info) return;
    const sid = newId();
    const opts = searchOpts.value;
    const { needle, regex, wholeWord } = engineSearch(q, opts);
    const n = tab.edits.value ? sourceCount(tab.edits.value) : info.pageCount;
    const order = shownOrder(tab);
    const startPage = Math.max(0, Math.min(tab.page.value, order.length - 1));
    const state: SearchState = {
      query: q, sid, hits: new Map(), places: placesOf(order), pages: [], snippets: new Map(), total: 0, error: null,
      active: null, done: false, limited: false, stepped: false, startPage, scanned: new Uint8Array(n), frontier: 0,
      wantSnippets: !!extra.snippets,
    };
    tab.search.value = state;
    // What the last search found isn't this one's: a search that finds nothing sends no hits to draw over it.
    tab.viewer?.setSearchHits(state.hits, null);
    // Pages are searched in parallel and finish out of order. Jump to the first
    // hit at or after where you are only once every page between here and it
    // has been searched — otherwise the view would bounce between hits.
    const settle = (cur: SearchState) => {
      if (cur.stepped || cur.active) return;
      const first = firstAtOrAfter(cur, cur.startPage);
      if (!first) return;
      const shown = shownOrder(tab);
      const offset = (cur.places.get(first.page)! - cur.startPage + shown.length) % shown.length;
      cur.frontier = searchedFrom(cur.scanned, shown, cur.startPage, cur.frontier);
      if (!cur.done && offset > cur.frontier) return;
      cur.active = first;
      tab.viewer?.setSearchHits(cur.hits, first);
      tab.search.value = { ...cur };
      onFirstReveal(tab);
    };
    api
      .search(info.docId, needle, { matchCase: opts.matchCase, regex, wholeWord, snippets: !!extra.snippets, start: order[startPage] ?? 0 }, sid, (ev) => {
        const cur = tab.search.value;
        if (!cur || cur.sid !== sid) return;
        if (ev.kind === "done") {
          const error = ev.error ? searchError(ev.error, opts.regex) : null;
          const next = { ...cur, done: true, error, limited: ev.limited };
          tab.search.value = next;
          tab.viewer?.setSearchHits(next.hits, next.active);
          settle(next);
          return;
        }
        if (ev.kind === "scanned") {
          cur.scanned.fill(1, ev.from, ev.to);
          settle(cur);
          return;
        }
        cur.hits.set(ev.page, ev.hits);
        if (ev.snippets.length) cur.snippets.set(ev.page, ev.snippets);
        // (A deleted page's hits are kept, not counted: see pagesMoved.)
        if (cur.places.has(ev.page)) {
          insertShown(cur, ev.page);
          cur.total += ev.hits.length;
        }
        tab.search.value = { ...cur };
        tab.viewer?.setSearchHits(cur.hits, cur.active);
        settle(cur);
      })
      .catch((e) => {
        const cur = tab.search.value;
        if (cur?.sid === sid) tab.search.value = { ...cur, done: true, error: String(e) };
        onError(e);
      });
  }, extra.delay ?? 160);
  timers.set(tab, timer);
}

/** What to say when a search failed. A pattern the engine couldn't read ("regcomp failure") is the user's to fix,
 *  and only a pattern they typed is blamed (Whole word makes one from plain text). One that ran too long on a
 *  page ("regexec failure") says that. Anything else (the file couldn't be read, a page failed) is said as it is. */
function searchError(error: string, typedPattern: boolean): string {
  if (/regcomp failure/i.test(error) && typedPattern) return "That pattern isn't valid.";
  if (/regexec failure/i.test(error)) return typedPattern ? "That pattern takes too long on this text: try a simpler one." : "Couldn't search this text for whole words: turn Whole word off.";
  return error;
}

export function reveal(tab: Tab) {
  const s = tab.search.value;
  const h = s?.active;
  if (!s || !h) return;
  const quad = s.hits.get(h.page)?.[h.index];
  tab.viewer?.setSearchHits(s.hits, h);
  if (quad) tab.viewer?.revealHit(h.page, quad);
}

export function stepSearch(tab: Tab, dir: 1 | -1) {
  const s = tab.search.value;
  if (!s || !s.total) return;
  tab.search.value = { ...s, active: step(s, dir), stepped: true };
  reveal(tab);
}

export function clearSearch(tab: Tab) {
  // Also a search still waiting for a pause in typing: it would start with the bar closed.
  clearTimeout(timers.get(tab));
  const s = tab.search.value;
  if (s) api.cancel([s.sid]).catch(() => {});
  tab.search.value = null;
  tab.viewer?.setSearchHits(new Map(), null);
}

/** First `limit` hits in page order, with snippets, for result lists. */
export function listHits(s: SearchState, limit: number): { page: number; index: number; snippet: string; occurrence: number }[] {
  const out: { page: number; index: number; snippet: string; occurrence: number }[] = [];
  for (const p of s.pages) {
    const hits = s.hits.get(p)!;
    const snips = s.snippets.get(p) ?? [];
    for (let i = 0; i < hits.length; i++) {
      // Several hits on one line share a snippet; remember which occurrence this one is.
      let occurrence = 0;
      while (occurrence < i && snips[i - 1 - occurrence] === snips[i]) occurrence++;
      out.push({ page: p, index: i, snippet: snips[i] ?? "", occurrence });
      if (out.length >= limit) return out;
    }
  }
  return out;
}

/** Selects a specific hit (e.g. picked from a list) and scrolls to it. */
export function selectHit(tab: Tab, page: number, index: number) {
  const s = tab.search.value;
  if (!s) return;
  tab.search.value = { ...s, active: { page, index }, stepped: true };
  reveal(tab);
}
