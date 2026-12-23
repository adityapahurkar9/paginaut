// Names for files made together, so none takes another's place.

/** `names` as they are, but no two the same (`key`: a name as the system tells files apart): one that's taken gets the
 *  first free " (2)", " (3)"… A name that's in the list as it is keeps it: "A", "A", "A (2)" are "A", "A (3)", "A (2)". */
export function ownNames(names: string[], key: (name: string) => string = (n) => n): string[] {
  const wanted = new Set(names.map(key));
  const taken = new Set<string>();
  return names.map((name) => {
    let pick = name;
    for (let n = 2; taken.has(key(pick)) || (pick !== name && wanted.has(key(pick))); n++) pick = `${name} (${n})`;
    taken.add(key(pick));
    return pick;
  });
}

/** Of the files that are there already, those the user hasn't been asked about (`asked`: the ones shown, if any were). */
export function notAsked(existing: string[], asked: string[] | null, key: (name: string) => string = (n) => n): string[] {
  const shown = new Set((asked ?? []).map(key));
  return existing.filter((p) => !shown.has(key(p)));
}
