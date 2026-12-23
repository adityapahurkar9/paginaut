// The box a draft is typed in, off the screen and back: its page can scroll away or be drawn again meanwhile.
import type { Draft } from "./drafts";
import type { Tab } from "./store";

/** Boxes being taken off a page or put back: leaving the field then isn't the user's doing. */
const inHand = new Set<HTMLElement>();
export const moving = (box: HTMLElement) => inHand.has(box);

/** Where the caret was in a box taken off the screen while it was typed in. */
const carets = new WeakMap<HTMLElement, Range | null>();

/** Takes the box off its page. If the page isn't there again at once, its text goes into the document (unless that
 *  failed before: it waits, and is shown again with the page). */
export function detach(tab: Tab, d: Draft, box: HTMLElement) {
  inHand.add(box);
  if (document.activeElement === box) {
    const sel = getSelection();
    carets.set(box, box.isContentEditable && sel?.rangeCount ? sel.getRangeAt(0).cloneRange() : null);
  }
  // (The range's ends are in the box itself: they hold while it's off the page.)
  const range = carets.get(box);
  const ends = range && [range.startContainer, range.startOffset, range.endContainer, range.endOffset] as const;
  box.remove();
  if (ends) {
    const again = document.createRange();
    again.setStart(ends[0], ends[1]);
    again.setEnd(ends[2], ends[3]);
    carets.set(box, again);
  }
  const left = () => {
    if (box.isConnected) return;
    carets.delete(box);
    if (!d.failed) void tab.drafts.put(d);
  };
  // (The pages of a file just saved take a moment to be there again. Asked now: the save can be over by then.)
  const saving = tab.drafts.held;
  setTimeout(() => {
    inHand.delete(box);
    if (saving) setTimeout(left, 500);
    else left();
  }, 0);
}

/** Puts the box back on its page, with the caret where it was. */
export function reattach(box: HTMLElement, root: HTMLElement) {
  root.append(box);
  if (!carets.has(box)) return;
  const range = carets.get(box);
  carets.delete(box);
  // (Once the page has the root.)
  queueMicrotask(() => {
    if (!box.isConnected) return;
    box.focus({ preventScroll: true });
    if (range) {
      getSelection()?.removeAllRanges();
      getSelection()?.addRange(range);
    }
  });
}
