// Text typed on a page (a text box, a paragraph) that isn't in the document yet. It belongs to its tab, not to the box
// it's typed in: a page scrolled away or drawn again takes the box off the screen, and the text is still here. So are
// the edits on their way to the document (a form field's value), which saving and closing wait for. While the file is
// written none goes in (it wouldn't be in the file, or land on another page): they wait, and go in after.

export interface Draft {
  /** The page it's on (by place in the file). */
  src: number;
  /** Puts it into the document. False (or an error): it couldn't be, which it has said itself. */
  write(): Promise<boolean>;
  /** It couldn't be written the last time. */
  failed?: boolean;
  /** It's being typed in right now. One that had to wait for a save isn't taken from under the caret after it. */
  typing?(): boolean;
}

export class Drafts {
  private list = new Set<Draft>();
  private going = new Map<Draft, Promise<boolean>>();
  private underway = new Set<Promise<unknown>>();
  private left = false;
  private last: Promise<unknown> = Promise.resolve();
  /** The one being written now, and when that's done. */
  private now: { d: Draft; done: Promise<unknown> } | null = null;
  private hold_: Promise<void> | null = null;
  /** Why the last edit wasn't taken in, for whoever has to say what that stopped. */
  why = "";

  /** Those not in the document yet, in the order they were opened. */
  all(): Draft[] {
    return [...this.list];
  }
  add(d: Draft) {
    this.list.add(d);
  }
  has(d: Draft) {
    return this.list.has(d);
  }
  /** It's in the document, or was given up. */
  drop(d: Draft) {
    this.list.delete(d);
  }
  /** The tab is gone: nothing of it is written any more. */
  clear() {
    this.list.clear();
  }

  /** Writes one, after any other being written: where it goes can be moved by that. One that can't be written stays. */
  put(d: Draft): Promise<boolean> {
    const now = this.going.get(d);
    if (now) return now;
    if (!this.list.has(d)) return Promise.resolve(true);
    const waits = this.held;
    const p = this.last.then(() => this.write(d, waits)).then((taken) => {
      this.going.delete(d);
      if (taken) this.list.delete(d);
      if (taken !== null) d.failed = !taken;
      return !!taken;
    });
    this.going.set(d, p);
    this.last = p;
    return this.track(p);
  }
  /** Null: it's left as it is, not tried. */
  private async write(d: Draft, waited: boolean): Promise<boolean | null> {
    for (; this.hold_; waited = true) await this.hold_;
    // (Dropped while it waited: there's nothing to write.)
    if (!this.list.has(d)) return true;
    if (waited && d.typing?.()) return null;
    const done = (async () => d.write())().catch(() => false);
    this.now = { d, done };
    const taken = await done;
    this.now = null;
    return taken;
  }
  /** It's going into the document (not just waiting to). */
  writing(d: Draft) {
    return this.now?.d === d;
  }

  /** None is written until the function this gives back is called: the file is being saved. Resolves once one being
   *  written is in. */
  async hold(): Promise<() => void> {
    let release = () => {};
    const held = new Promise<void>((r) => (release = r));
    this.hold_ = held;
    await this.now?.done;
    return () => {
      if (this.hold_ === held) this.hold_ = null;
      release();
    };
  }
  get held() {
    return !!this.hold_;
  }
  /** The pages have other places now (a save that moved or left out some): `at` gives a page's new one. What was typed
   *  on a page that's gone goes with it. */
  moved(at: (src: number) => number | undefined) {
    for (const d of [...this.list]) {
      const src = at(d.src);
      if (src === undefined) this.list.delete(d);
      else d.src = src;
    }
  }

  /** Counts `p` as an edit under way until it settles. One that fails, or comes to `false`, wasn't taken in: whoever
   *  waits for it is told (settle), so nothing is called saved without it. */
  track<T>(p: Promise<T>): Promise<T> {
    this.underway.add(p);
    const done = () => this.underway.delete(p);
    p.then(done, done);
    return p;
  }

  /** Writes all there is (what couldn't be before is tried again) and waits for every edit under way. False when one of
   *  them wasn't taken in. */
  async settle(): Promise<boolean> {
    if (!this.left) {
      this.why = "";
      for (const d of this.list) void this.put(d);
    }
    let taken = true;
    while (this.underway.size) for (const r of await Promise.allSettled([...this.underway])) if (r.status === "rejected" || r.value === false) taken = false;
    return taken || this.left;
  }

  /** The tab is closing without them (they're kept until it has), or (false) it isn't after all. */
  leaveOut(on: boolean) {
    this.left = on;
  }
}

/** The one of `list` that `same` takes, nearest to where it was (`r`: left, top…). Null when there's none. */
export function nearest<P extends { r: number[] }>(list: P[], r: number[], same: (p: P) => boolean): P | null {
  const off = (p: P) => Math.hypot(p.r[0] - r[0], p.r[1] - r[1]);
  return list.filter(same).reduce<P | null>((best, p) => (!best || off(p) < off(best) ? p : best), null);
}

/** The paragraph `was` among those a page has now: the one that says the same in the same size, nearest to where it
 *  was. Null when there's none. */
export const sameParagraph = <P extends { t: string; s: number; r: number[] }>(now: P[], was: P): P | null =>
  nearest(now, was.r, (p) => p.t === was.t && Math.abs(p.s - was.s) < 0.1);
