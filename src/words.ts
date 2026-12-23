// What a search looks for, as a pattern: for the engine (pages) and for the text of Read and Book mode.

export interface FindOptions {
  matchCase: boolean;
  wholeWord: boolean;
  regex: boolean;
}

/** What words are made of, in any script: letters, digits, marks (accents written on their own) and "_". */
const WORD = "[\\p{L}\\p{N}\\p{M}_]";
/** Between a word and something else, or beside something that isn't a word at all (looking for "(x)", say). `\b` knows only
 *  A to Z: it sees no word in "привет" and two in "caféine". */
const EDGE = [`(?:(?<!${WORD})|(?!${WORD}))`, `(?:(?!${WORD})|(?<!${WORD}))`];

const escaped = (s: string) => s.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");

/** `query` as a pattern for the text itself; null when it isn't a valid one. */
export function findPattern(query: string, o: FindOptions): RegExp | null {
  const body = o.regex ? query : escaped(query);
  try {
    // On its own first: "a)(b" must not become valid by what's put round it.
    new RegExp(body, "u");
    return new RegExp(o.wholeWord ? `${EDGE[0]}(?:${body})${EDGE[1]}` : body, o.matchCase ? "gu" : "giu");
  } catch {
    return null;
  }
}

/** Where `re` (from findPattern) matches in `text`: [from, to), none of them empty. */
export function* matches(re: RegExp, text: string): Generator<[number, number]> {
  // (matchAll steps over an empty match by a whole letter: by hand, "^" on a text that starts with an emoji never ended.)
  for (const m of text.matchAll(re)) if (m[0]) yield [m.index!, m.index! + m[0].length];
}

/** The same for the engine. Its patterns know words of A to Z only, so it checks the edges itself (`wholeWord`, see
 *  fo_text_match_json); the pattern rules out what it can, so it finds a match further on in the same place. */
export function engineSearch(query: string, o: FindOptions): { needle: string; regex: boolean; wholeWord: boolean } {
  if (!o.wholeWord) return { needle: query, regex: o.regex, wholeWord: false };
  const edge = "(?:\\b|(?![0-9A-Za-z_]))";
  return { needle: `${edge}(?:${o.regex ? query : escaped(query)})${edge}`, regex: true, wholeWord: true };
}
