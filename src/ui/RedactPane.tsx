// The Redact pane (right side, like Sign and Convert, so the page makes room for it): mark (by hand or by search),
// then remove or cover; and Sanitize.
import { useEffect, useRef, useState } from "preact/hooks";
import { X } from "lucide-preact";
import { docSigs } from "../dsc";
import { foundText } from "../hits";
import { isClean, leftText, leftToast, type LeftFound } from "../leftovers";
import {
  applyRedactions, checkHits, clearMarks, findAll, findLeftovers, markAll, PATTERNS, redactAreas, redactMarks, redactTab, refreshMarks, sanitize, stopRedact,
} from "../redact";
import { bookScreen } from "../modes";
import { pane } from "../panes";
import { ask, showToast, type Tab } from "../store";

const rgbOf = (hex: string): [number, number, number] => [1, 3, 5].map((i) => parseInt(hex.slice(i, i + 2), 16) / 255) as [number, number, number];

export function RedactPane() {
  const tab = redactTab.value;
  if (pane.value !== "redact" || !tab || bookScreen.value) return null;
  return <RedactBody key={tab.key} tab={tab} />;
}

interface Found {
  /** What was looked for, and in which state of the document. */
  of: string;
  hits: Map<number, number[][]>;
  count: number;
  pages: number;
  limited: boolean;
  partial: boolean;
  /** Matches that couldn't be checked, the pages they're on, and the check again. */
  unchecked: { count: number; pages: number[]; again: () => void } | null;
}

function RedactBody({ tab }: { tab: Tab }) {
  const [query, setQuery] = useState("");
  const [regex, setRegex] = useState(false);
  const [last, setFound] = useState<Found | null>(null);
  const [cover, setCover] = useState(false);
  const [color, setColor] = useState("#000000");
  const [labelOn, setLabelOn] = useState(false);
  const [label, setLabel] = useState("REDACTED");
  const [what, setWhat] = useState(1 | 2 | 4);
  const [busy, setBusy] = useState("");
  const [error, setError] = useState("");
  // Where the words last removed still are, and all that were looked for.
  const [left, setLeft] = useState<{ found: LeftFound; words: string[] } | null>(null);
  const stopLooking = useRef<(() => void) | null>(null);
  useEffect(() => () => stopLooking.current?.(), []);
  // Undo and redo change the marks too.
  const version = tab.historyVersion.value;
  useEffect(() => {
    void refreshMarks(tab);
  }, [version]);
  // What was found is for what's asked now, in the document as it is now: anything else must not be marked.
  const asked = (needle: string, re: boolean) => JSON.stringify([tab.info.value?.docId, tab.historyVersion.value, re, needle]);
  const found = last?.of === asked(query, regex) ? last : null;
  const marks = redactMarks.value;
  const signed = docSigs(tab).value?.some((s) => s.signed);

  const find = async (needle: string, re: boolean, matchCase: boolean, check?: (text: string) => boolean) => {
    if (!needle.trim() || busy) return;
    setError("");
    setFound(null);
    setBusy("Finding…");
    // (Changed while it was looking: the answer is to a question nobody asks any more, and isn't shown.)
    const of = asked(needle, re);
    const sum = (m: Map<number, number[][]>) => [...m.values()].reduce((n, l) => n + l.length, 0);
    try {
      const r = await findAll(tab, needle, re, matchCase);
      const { hits, unchecked } = check ? await checkHits(tab, r.hits, check) : { hits: r.hits, unchecked: new Map<number, number[][]>() };
      const order = tab.edits.value?.order;
      setFound({
        of, hits, count: sum(hits), pages: hits.size, limited: r.limited, partial: r.partial,
        unchecked: unchecked.size
          ? {
              count: sum(unchecked),
              pages: [...unchecked.keys()].map((p) => (order ? order.indexOf(p) : p) + 1).sort((a, b) => a - b),
              again: () => void find(needle, re, matchCase, check),
            }
          : null,
      });
    } catch (e) {
      setError(String(e));
      setFound(null);
    } finally {
      setBusy("");
    }
  };

  const markFound = async () => {
    if (!found?.count) return;
    setBusy("Marking…");
    try {
      const n = await markAll(tab, found.hits);
      showToast(`Marked ${n} ${n === 1 ? "match" : "matches"} · Ctrl+Z to undo`);
      setFound(null);
    } catch (e) {
      setError(String(e));
    } finally {
      setBusy("");
    }
  };

  /** Looks for removed words in the rest of the document, and shows where they are. Null: stopped, or it couldn't. */
  const look = async (words: string[]): Promise<LeftFound | null> => {
    if (!words.length) return null;
    setBusy("Checking the rest of the file…");
    try {
      const found = await findLeftovers(tab, words, (stop) => (stopLooking.current = stop));
      setLeft(found && !isClean(found) ? { found, words } : null);
      return found;
    } catch (e) {
      setError(`Couldn't check the rest of the file: ${e}`);
      return null;
    } finally {
      stopLooking.current = null;
      setBusy("");
    }
  };

  const apply = async () => {
    const how = cover
      ? "The marked places get covered with boxes. The text stays in the file underneath: anyone can still copy or search it. Use this only to hide things from view."
      : "What's under the marks — text, picture pixels, drawings — is deleted from the pages, with the hidden copies tagged PDFs keep of it. The rest of the file is then checked for the same words. Save to make it permanent (Save a copy keeps the original as it is).";
    const go = await ask(cover ? "Cover the marked places?" : "Remove what's under the marks?", how, [
      { label: cover ? "Cover" : "Remove", value: "go", primary: true },
      { label: "Cancel", value: "cancel" },
    ]);
    if (go !== "go") return;
    setError("");
    setLeft(null);
    setBusy(cover ? "Covering…" : "Removing…");
    try {
      const r = await applyRedactions(tab, cover, rgbOf(color), labelOn ? label.trim() : "");
      if (cover) showToast(`Covered ${r.marks} ${r.marks === 1 ? "place" : "places"} on ${r.pages} ${r.pages === 1 ? "page" : "pages"}. The text is still underneath (${r.left} letters). Ctrl+Z to undo`, 9000);
      else if (r.left) showToast(`Removed under ${r.marks} marks, but ${r.left} letters can still be read there (drawn in an unusual way). Check those places before sharing.`, 12000);
      if (cover) return;
      const found = await look(r.terms.words);
      if (r.left) return;
      const done = `Removed what was under ${r.marks} ${r.marks === 1 ? "mark" : "marks"} on ${r.pages} ${r.pages === 1 ? "page" : "pages"}`;
      showToast(`${done} · checked: nothing readable left there; ${leftToast(found, r.terms.words.length, r.terms.more)} · save to keep it`, 12000);
    } catch (e) {
      setError(String(e));
    } finally {
      setBusy("");
    }
  };

  const clean = async () => {
    if (!what) return;
    setBusy("Sanitizing…");
    setError("");
    try {
      const r = await sanitize(tab, what);
      const parts = [
        what & 1 ? `${r.meta} metadata entries` : "",
        what & 2 ? `${r.scripts} scripts` : "",
        what & 4 ? `${r.files} attached files` : "",
        what & 8 ? `${r.comments} comments` : "",
        what & 16 ? `${r.hidden} hidden letters` : "",
      ].filter(Boolean);
      showToast(`Removed ${parts.join(", ")} · Ctrl+Z to undo`, 8000);
    } catch (e) {
      setError(String(e));
    } finally {
      setBusy("");
    }
  };

  const opt = (bit: number, name: string, note?: string) => (
    <label class="check-row rd-opt">
      <input type="checkbox" checked={(what & bit) !== 0} onChange={(e) => setWhat((e.target as HTMLInputElement).checked ? what | bit : what & ~bit)} />
      <span>
        {name}
        {note && <small>{note}</small>}
      </span>
    </label>
  );

  return (
    <aside class="signpane redactpane" aria-label="Redact">
      <div class="signpane-head">
        <strong>Redact</strong>
        <button class="ib sm" aria-label="Close the Redact pane" title="Close" onClick={stopRedact}>
          <X size={15} />
        </button>
      </div>
      <div class="signpane-body">
      {signed && <span class="secure-warn">This file is digitally signed; redacting changes it, so its signatures will no longer be valid.</span>}

      <section class="pane-sec">
        <h3>Mark</h3>
        <span class="hint">Drag over text to mark it. Where the text is part of the picture (scans, pages saved as pictures), the box you drag is marked.</span>
        <label class="check-row">
          <input type="checkbox" checked={redactAreas.value} onChange={(e) => (redactAreas.value = (e.target as HTMLInputElement).checked)} /> Mark boxes even over text
        </label>
      </section>

      <section class="pane-sec">
        <h3>Find and mark</h3>
        <div class="ps-line">
          <input
            class="inp sm"
            placeholder={regex ? "Pattern" : "Word or phrase"}
            value={query}
            onInput={(e) => setQuery((e.target as HTMLInputElement).value)}
            onKeyDown={(e) => {
              e.stopPropagation();
              if (e.key === "Enter") void find(query, regex, false);
            }}
          />
          <button class="btn sm" disabled={!query.trim() || !!busy} onClick={() => void find(query, regex, false)}>
            Find
          </button>
        </div>
        <label class="check-row">
          <input type="checkbox" checked={regex} onChange={(e) => setRegex((e.target as HTMLInputElement).checked)} /> Pattern (regular expression)
        </label>
        <div class="rd-chips">
          {PATTERNS.map((p) => (
            <button
              key={p.name}
              class="btn ghost sm"
              title={`Like ${p.hint}`}
              disabled={!!busy}
              onClick={() => {
                setQuery(p.re);
                setRegex(true);
                void find(p.re, true, true, p.check);
              }}
            >
              {p.name}
            </button>
          ))}
        </div>
        {found && (
          <div class="ps-line">
            <span class={found.limited || found.partial ? "rd-warn" : "hint"} style={{ flex: 1 }}>
              {foundText({ ...found, unchecked: !!found.unchecked })}
            </span>
            {found.count > 0 && (
              <button class="btn pri sm" disabled={!!busy} onClick={() => void markFound()}>
                Mark all {found.count}
              </button>
            )}
          </div>
        )}
        {found?.unchecked && (
          <span class="rd-warn">
            {found.unchecked.count === 1 ? "1 possible match" : `${found.unchecked.count} possible matches`} couldn't be checked, on{" "}
            {found.unchecked.pages.length === 1 ? "page" : "pages"} {found.unchecked.pages.slice(0, 12).join(", ")}
            {found.unchecked.pages.length > 12 ? "…" : ""}: look there yourself, or{" "}
            <button class="linkish" disabled={!!busy} onClick={found.unchecked.again}>
              check again
            </button>
          </span>
        )}
      </section>

      <section class="pane-sec">
        <h3>Apply</h3>
        <span class="hint">
          {marks.marks ? `${marks.marks} ${marks.marks === 1 ? "mark" : "marks"} on ${marks.pages} ${marks.pages === 1 ? "page" : "pages"}.` : "No marks yet."}
          {marks.marks > 0 && (
            <button class="linkish" disabled={!!busy} onClick={() => void clearMarks(tab).then((n) => n && showToast(`Took off ${n} marks · Ctrl+Z to undo`))}>
              Clear marks
            </button>
          )}
        </span>
        <div class="seg nowrap">
          <button class={`segb ${!cover ? "on" : ""}`} onClick={() => setCover(false)}>
            Remove
          </button>
          <button class={`segb ${cover ? "on" : ""}`} onClick={() => setCover(true)}>
            Cover only
          </button>
        </div>
        <span class={cover ? "rd-warn" : "hint"}>
          {cover ? "Not secure: the text stays in the file under the boxes and can still be copied or searched." : "Secure: what's under the marks is deleted, then the rest of the file is checked for the same words."}
        </span>
        <div class="ps-line">
          <span class="hint">Box</span>
          <input type="color" value={color} aria-label="Box colour" onInput={(e) => setColor((e.target as HTMLInputElement).value)} />
          <label class="check-row">
            <input type="checkbox" checked={labelOn} onChange={(e) => setLabelOn((e.target as HTMLInputElement).checked)} /> Text on boxes
          </label>
          {labelOn && <input class="inp sm" value={label} onInput={(e) => setLabel((e.target as HTMLInputElement).value)} onKeyDown={(e) => e.stopPropagation()} />}
        </div>
      </section>

      {left && <StillThere tab={tab} left={left.found} busy={!!busy} again={() => void look(left.words).then((f) => f && isClean(f) && showToast("Not found in the rest of the file any more"))} find={(w) => {
        setQuery(w);
        setRegex(false);
        void find(w, false, false);
      }} close={() => setLeft(null)} />}

      <section class="pane-sec">
        <h3>Sanitize the whole document</h3>
        {opt(1, "Metadata", "title, author, dates, editing history")}
        {opt(2, "Scripts", "JavaScript; forms lose their calculations")}
        {opt(4, "Attached files")}
        {opt(8, "Comments", "notes, highlights, drawings")}
        {opt(16, "Hidden text", "invisible text; also takes out recognized text (OCR), so scans can't be searched")}
        <button class="btn sm" disabled={!what || !!busy} onClick={() => void clean()} style={{ alignSelf: "flex-start" }}>
          Sanitize
        </button>
      </section>

      {error && <span class="error-text">{error}</span>}
      </div>
      <div class="lp-actions redact-foot">
        {busy && (
          <span class="secure-busy" style={{ flex: 1 }}>
            <span class="spin" /> {busy}
          </span>
        )}
        {!busy && <span style={{ flex: 1 }} />}
        <button class="btn pri" disabled={!marks.marks || !!busy} onClick={() => void apply()}>
          {cover ? "Cover" : "Remove"} {marks.marks || ""}
        </button>
      </div>
    </aside>
  );
}

/** Where the removed words still are: to look at and decide, nothing is taken out by itself (a common word, or a short
 *  number, can be there for good reasons). */
function StillThere(p: { tab: Tab; left: LeftFound; busy: boolean; again: () => void; find: (word: string) => void; close: () => void }) {
  const { pages, groups, unread, words } = p.left;
  const go = (view: number) => (
    <button key={view} class="linkish" onClick={() => p.tab.viewer?.goToPage(view)}>
      {view + 1}
    </button>
  );
  const kinds = new Set(groups.map((g) => g.kind));
  return (
    <section class="pane-sec rd-left" aria-label="Still in the file">
      <h3>Still in the file</h3>
      {(pages.length > 0 || groups.length > 0) && <span class="rd-warn">Words you removed are still in {leftText(p.left)}. Look whether they should go too.</span>}
      {groups.map((g) => (
        <div key={g.kind} class="rd-place">
          <strong>{g.name}</strong>
          {g.places.slice(0, 5).map((x, i) => (
            <span key={i} class="hint">
              “{x.text}”{x.page !== null && <> · page {go(x.page)}</>}
            </span>
          ))}
          {g.places.length > 5 && <span class="hint">and {g.places.length - 5} more</span>}
        </div>
      ))}
      {pages.length > 0 && (
        <div class="rd-place">
          <strong>On {pages.length === 1 ? "1 page" : `${pages.length} pages`}</strong>
          <span class="hint rd-pages">
            {pages.slice(0, 40).map((x) => go(x.view))}
            {pages.length > 40 && "…"}
          </span>
          <span class="hint">Find one to mark it:</span>
          <div class="rd-chips">
            {words.filter((w) => pages.some((x) => x.words.includes(w))).slice(0, 12).map((w) => (
              <button key={w} class="btn ghost sm" title={`Find “${w}”`} disabled={p.busy} onClick={() => p.find(w)}>
                {w.length > 28 ? `${w.slice(0, 27)}…` : w}
              </button>
            ))}
          </div>
        </div>
      )}
      {unread.length > 0 && (
        <span class="rd-warn">
          {unread.length === 1 ? "Page" : "Pages"} {unread.slice(0, 12).map((v) => v + 1).join(", ")}
          {unread.length > 12 ? "…" : ""} couldn't be read: look there yourself.
        </span>
      )}
      {(kinds.has("details") || kinds.has("comment") || kinds.has("script") || kinds.has("file")) && <span class="hint">Sanitize, below, takes out document details, comments, scripts and attached files.</span>}
      {kinds.has("bookmark") && <span class="hint">Rename or delete bookmarks in the Bookmarks panel.</span>}
      <span class="hint">Pictures and what's inside attached files aren't read.</span>
      <div class="ps-line">
        <button class="btn sm" disabled={p.busy} onClick={p.again}>
          Check again
        </button>
        <button class="btn ghost sm" onClick={p.close}>
          Dismiss
        </button>
      </div>
    </section>
  );
}
