// What a document's signatures come to, and how that's said. No more here than words and rules, so that they can be
// tested without the app (tools/unit-test.mjs).

export interface SigCheck {
  intact: boolean;
  signer: string;
  issuer: string;
  email: string;
  trust: "trusted" | "expired" | "untrusted" | "incomplete" | "revoked" | "invalid" | "unknown";
  detail: string;
  notAfter: number;
  /** Trusted timestamp (seconds since 1970), 0 when there's none. */
  timestamp: number;
  /** Who issued the timestamp. */
  tsa: string;
  timestampTrusted: boolean;
}

export interface SigInfo {
  i: number;
  name: string;
  page: number;
  signed: boolean;
  /** Something was saved after this signature (another signature, comments, form entries…). */
  changed: boolean;
  /** Whether what the pages show was changed after it (pages added, removed, moved or turned, their content, the layers
   *  shown). "unknown": it couldn't be told, which is said as a warning, never taken for "same". */
  pages?: "same" | "changed" | "unknown";
  /** Saves ago a change beyond filling in forms and signing was saved (0: none, below 0: couldn't be judged). */
  invalidAt: number;
  /** What the signature allows after it: its certification level (1 nothing, 2 forms and signing, 3 comments too;
   *  0: it doesn't certify), and whether it locks form fields. */
  mdp?: number;
  lock?: boolean;
  end: number;
  reason: string;
  location: string;
  m: string;
  sub: string;
  check?: SigCheck;
  /** Signing time (seconds since 1970), from the signature. */
  time?: number;
}

export type Verdict = "valid" | "warn" | "invalid";

/** Adobe-style verdict for one signature. */
export function verdictOf(s: SigInfo): Verdict {
  const c = s.check;
  if (!c || !c.intact || c.trust === "invalid" || c.trust === "revoked") return "invalid";
  const later = laterChange(s);
  if (later === "broken") return "invalid";
  if (later === "unsure") return "warn";
  // Expired since: valid only when a trusted timestamp proves it was signed while the certificate was good. On the
  // signer's own word for the time, anyone holding an expired certificate could date a signature back.
  if (c.trust === "expired") return c.timestamp && c.timestampTrusted ? "valid" : "warn";
  return c.trust === "trusted" ? "valid" : "warn";
}

/**
 * Whether what was saved after the signature is something the signature allows. A signature covers the file up to
 * itself, and later changes are added after it. One that certifies the document or locks fields says what may still
 * change; an ordinary one says nothing against changes, so they don't break it, but a change to the pages themselves
 * (not comments, form entries or more signatures) is said, as a warning. "broken": a change it doesn't allow was saved
 * after it. "unsure": such a change after an ordinary signature, or one that can't be judged (it allows comments, and
 * what changed is more than filling in forms; or what the pages showed when it was signed couldn't be read).
 */
export function laterChange(s: SigInfo): "ok" | "broken" | "unsure" {
  if (!s.changed) return "ok";
  const mdp = s.mdp ?? 0;
  // Certified with no changes allowed: anything saved after it breaks it.
  if (mdp === 1) return "broken";
  // An ordinary signature forbids nothing, and what it signed is still there: not broken, but the pages shown now
  // aren't the ones signed.
  const pages = s.pages ?? "unknown";
  if (!mdp && !s.lock) return pages === "same" ? "ok" : "unsure";
  // No certification or lock allows the pages themselves to be changed, one that allows comments included.
  if (pages === "changed") return "broken";
  const at = s.invalidAt ?? 0;
  if (at < 0) return "unsure";
  if (at === 0) return pages === "same" ? "ok" : "unsure";
  // More than filling in forms and signing was saved after it.
  return mdp === 3 ? "unsure" : "broken";
}

/** What the signature says, in full. `system`: whose list of trusted certificates it was checked with. */
export function describe(s: SigInfo, system: string): string {
  const c = s.check;
  if (!c) return "Not checked.";
  if (!c.intact) return c.detail || "The signature doesn't match the document.";
  const later = laterChange(s);
  if (later === "broken") {
    return (
      (s.mdp === 1
        ? "Not valid any more: this signature certified the document with no changes allowed, and changes were saved after it."
        : s.mdp === 2
          ? "Not valid any more: this signature certified the document allowing only forms to be filled in and signed, and other changes were saved after it."
          : s.mdp === 3
          ? "Not valid any more: this signature certified the document allowing forms and comments, and the pages themselves were changed after it."
          : "Not valid any more: this signature locks parts of the document, and changes it doesn't allow were saved after it.") +
      " Open the signed version to see exactly what was signed."
    );
  }
  const parts: string[] = [];
  // With changes saved after it, what holds is only that the version signed is still in the file, unaltered.
  const same =
    later === "unsure" ? "the version that was signed is unaltered"
    : s.changed ? "the pages' own content hasn't been altered since it was signed"
    : "the document hasn't been altered since it was signed";
  const Same = same[0].toUpperCase() + same.slice(1);
  const valid = later === "unsure" ? "" : "Signature is valid: ";
  parts.push(
    c.trust === "trusted" ? `${valid}${valid ? same : Same}, and ${system} trusts the certificate.`
    : c.trust === "expired" && c.timestamp && c.timestampTrusted ? `${valid}${valid ? same : Same}. ${c.detail}`
    : c.trust === "expired" ? `${Same}, but when it was signed can't be confirmed. ${c.detail}`
    : `${Same}, but the signer's identity couldn't be confirmed. ${c.detail}`,
  );
  if (c.timestamp && c.timestampTrusted) parts.push(`A trusted timestamp proves it was signed on ${new Date(c.timestamp * 1000).toLocaleString()}.`);
  else if (c.timestamp) parts.push("It has a timestamp, but Windows doesn't trust the service that issued it.");
  if (later === "unsure") {
    parts.push(
      s.pages !== "changed" && s.pages !== "same"
        ? "Changes were saved after this signature, and Paginaut couldn't tell whether the pages still show what was signed (the file is damaged or unusually made)."
        : !s.mdp && !s.lock
        ? "The pages were changed after this signature: what they show now isn't what was signed."
        : (s.invalidAt ?? 0) < 0
        ? "Changes were saved after this signature, and Paginaut couldn't read the file's history to tell whether the signature allows them."
        : "This signature certified the document allowing forms and comments, and changes were saved after it that may be more than that.",
      "Open the signed version to see exactly what was signed.",
    );
  } else if (s.changed) parts.push("Something was saved after this signature: comments, form entries or more signatures, which it doesn't cover. Comments and form entries can cover what's on a page. Open the signed version to see exactly what was signed.");
  return parts.join(" ");
}

/** The verdict on a document with these signatures. */
export function overall(list: SigInfo[]): Verdict {
  const v = list.map(verdictOf);
  return v.includes("invalid") ? "invalid" : v.includes("warn") ? "warn" : "valid";
}

/** The bar over a signed document. */
export function barText(signed: SigInfo[]): string {
  const v = overall(signed);
  const names = [...new Set(signed.map((s) => s.check?.signer || "unknown"))];
  const who = names.length === 1 ? names[0] : `${names.length} people`;
  // Two warnings that can both hold: neither hides the other.
  const later = signed.filter((s) => laterChange(s) === "unsure");
  const doubt = signed.some((s) => s.check && s.check.trust !== "trusted" && !(s.check.trust === "expired" && s.check.timestamp && s.check.timestampTrusted));
  const changed = later.some((s) => s.pages === "changed") ? "The document was changed after signing" : "The document may have been changed after signing";
  // Something no signature here covers. (What was added before the last one, that one covers.)
  const added = signed.every((s) => s.changed);
  if (v === "valid") return `Signed by ${who}. ${signed.length > 1 ? "All signatures are" : "The signature is"} valid.${added ? " Comments, form entries or signatures were added after signing: see Details." : ""}`;
  if (v === "warn" && later.length) return `Signed by ${who}. ${changed}${doubt ? ", and the signer's certificate couldn't be confirmed" : ""}: see Details.`;
  if (v === "warn")
    return `Signed by ${who}. ${added ? "The pages' own content is unchanged, though comments or form entries may have been added after signing" : "Unchanged since signing"}, but the signer's certificate couldn't be confirmed.`;
  return `Signed by ${who}. At least one signature is invalid.`;
}

// ---------------------------------------------------------------- before changing a signed file

/** The signatures a file has (not the empty fields for one), each told apart from one added later. */
export const signedKeys = (sigs: SigInfo[] | null): string[] => (sigs ?? []).filter((s) => s.signed).map((s) => `${s.name}|${s.end}`);

/** Whether to ask before the file is changed: it has a signature that `agreed` (signedKeys) hasn't, or its signatures
 *  couldn't be read (null). */
export const asksFor = (sigs: SigInfo[] | null, agreed: Set<string>): boolean => !sigs || signedKeys(sigs).some((k) => !agreed.has(k));
