// Digital signatures (DSC tokens and other certificates in the Windows store):
// signing a document, and checking the signatures a document has.
import { signal, type Signal } from "@preact/signals";
import { invoke } from "@tauri-apps/api/core";
import { save as saveDialog } from "@tauri-apps/plugin-dialog";
import { annotTool, registerBoxer } from "./annots";
import { openSignPane } from "./sign";
import type { DocInfo, Widget } from "./api";
import { adoptSaved, onDocReady, save, whileSaving } from "./pages";
import { onSignatureClick } from "./forms";
import type { SigInfo } from "./sigtext";
import { ask, askSecret, baseName, onLinux, samePath, settings, showToast, tabs, updateSettings, type Tab } from "./store";

export interface CertSummary {
  thumb: string;
  name: string;
  issuer: string;
  email: string;
  org: string;
  notBefore: number;
  notAfter: number;
  provider: string;
  hardware: boolean;
  current: boolean;
  /** Looks meant for signing documents (others are hidden until asked for). */
  likely: boolean;
  /** Linux: the token has its own keypad (the PIN is typed there, not here). */
  pinpad: boolean;
}

/** An online check of whether a signer's certificate was revoked. */
export interface Revocation {
  status: "good" | "revoked" | "unknown";
  detail: string;
}

/** The timestamp service used unless another is set (Settings › Signing). */
export const DEFAULT_TSA = "http://timestamp.digicert.com";

/** A certificate file chosen for this session (the password is never saved). */
export interface PfxChoice {
  path: string;
  password: string;
  cert: CertSummary;
}

/** Everything about how the next signature is made, chosen in the dialog. */
export interface SignSetup {
  cert: CertSummary;
  reason: string;
  location: string;
  /** Saved handwritten signature (base64 PNG) to show in the box. */
  image: string | null;
  showDate: boolean;
  lock: boolean;
  /** "box": draw it on a page; "invisible": no box. */
  place: "box" | "invisible";
  /** Save as a new file (recommended) or sign this one in place. */
  newFile: boolean;
  /** Add a trusted timestamp (needs internet). */
  timestamp: boolean;
  /** Signing with a certificate file instead of one from the store. */
  pfx?: PfxChoice;
}

/** An empty signature field of a form you clicked: the next signature goes in it. */
export const signField = signal<{ tab: Tab; src: number; w: Widget } | null>(null);

// ---------------------------------------------------------------- checking

const lists = new WeakMap<Tab, Signal<SigInfo[] | null>>();
export function docSigs(tab: Tab): Signal<SigInfo[] | null> {
  let s = lists.get(tab);
  if (!s) {
    s = signal(null);
    lists.set(tab, s);
  }
  return s;
}

/** Each tab's last check, under way or done: its signatures, or null when they couldn't be read. */
const checks = new WeakMap<Tab, Promise<SigInfo[] | null>>();

/** Reads and checks the document's signatures (in the background). */
export async function loadSignatures(tab: Tab) {
  const info = tab.info.value;
  const check = info?.isPdf ? invoke<SigInfo[]>("signatures", { doc: info.docId }).catch(() => null) : Promise.resolve([]);
  checks.set(tab, check);
  const list = await check;
  // (Checked again since, after a save: this answer is about how it was before.)
  if (checks.get(tab) === check) docSigs(tab).value = list ?? [];
}

/** The document's signatures, once they've been checked. Null: they couldn't be. */
export async function signaturesOf(tab: Tab): Promise<SigInfo[] | null> {
  if (!checks.has(tab)) void loadSignatures(tab);
  for (;;) {
    const check = checks.get(tab)!;
    const list = await check;
    if (checks.get(tab) === check) return list;
  }
}

/** Asks the signer's certificate authority, online, whether the certificate was revoked. */
export async function checkRevocation(tab: Tab, s: SigInfo): Promise<Revocation | null> {
  const info = tab.info.value;
  if (!info) return null;
  try {
    return await invoke<Revocation>("signature_revocation", { doc: info.docId, i: s.i });
  } catch (e) {
    return { status: "unknown", detail: String(e) };
  }
}

/** A certificate file's certificate (checks the password too). */
export async function openPfx(path: string, password: string): Promise<CertSummary> {
  return invoke<CertSummary>("pfx_summary", { path, password });
}

/** Opens the document exactly as signature `s` signed it, in a new tab. */
export async function openSignedVersion(tab: Tab, s: SigInfo) {
  const info = tab.info.value;
  if (!info) return;
  try {
    const path = await invoke<string>("signed_version", { doc: info.docId, i: s.i });
    const { openFiles } = await import("./store");
    await openFiles([path]);
  } catch (e) {
    showToast(String(e), 5000);
  }
}

// ---------------------------------------------------------------- signing

onDocReady((tab) => void loadSignatures(tab));

// A form's signature field: sign an empty one; show the details of a signed one.
onSignatureClick((tab, src, w) => {
  if (!w.signed) return startSigning(tab, { src, w });
  openSignPane("doc");
});

export async function listCerts(): Promise<CertSummary[]> {
  if (onLinux) await invoke("pkcs11_module", { path: settings.value.dsc.pkcs11 ?? null });
  return invoke<CertSummary[]>("certs");
}

/** Linux: a DSC token's driver (a PKCS#11 .so file) to look in as well; null forgets it. */
export function setTokenDriver(path: string | null) {
  updateSettings({ dsc: { ...settings.value.dsc, pkcs11: path ?? undefined } });
}

let pending: { tab: Tab; setup: SignSetup } | null = null;

/** Opens the Sign pane at the certificate section; with `field`, the next signature goes into that form field. */
export function startSigning(tab: Tab, field?: { src: number; w: Widget }) {
  signField.value = field ? { tab, ...field } : null;
  openSignPane("dsc");
}

/** The Sign button: saves unsaved changes first, then signs straight away (invisible, or a form's field) or lets you draw the box. */
export async function proceed(tab: Tab, setup: SignSetup) {
  const info = tab.info.value;
  if (!info?.isPdf) return showToast("Only PDFs can be signed. Save this file as a PDF first (Save as PDF).", 4000);
  if (tab.dirty.value) {
    const r = await ask("Save before signing?", "A digital signature covers the document as it's saved, so your changes need saving first.", [
      { label: "Cancel", value: "cancel" },
      { label: "Save", value: "save", primary: true },
    ]);
    if (r !== "save" || !(await save(tab))) return;
  }
  const f = signField.value?.tab === tab ? signField.value : null;
  const field = f ? { src: f.src, w: f.w } : undefined;
  signField.value = null;
  rememberChoices(setup);
  if (field) return void finish(tab, setup, field.src, undefined, field.w.n);
  if (setup.place === "invisible") return void finish(tab, setup, 0);
  pending = { tab, setup };
  annotTool.value = "box:dsc";
  showToast("Drag a box on the page where the signature should go.", 4000);
}

registerBoxer("dsc", (tab, src, rect) => {
  const p = pending;
  pending = null;
  if (!p || p.tab !== tab) return;
  // A click instead of a drag: a box of the usual size there.
  let r = rect;
  if (r[2] - r[0] < 20 || r[3] - r[1] < 12) r = [rect[0] - 90, rect[1] - 30, rect[0] + 90, rect[1] + 30];
  void finish(tab, p.setup, src, r);
});

/** PDF_SIGNATURE_SHOW_* */
const SHOW_LABELS = 1, SHOW_DATE = 4, SHOW_TEXT_NAME = 8, SHOW_GRAPHIC_NAME = 16;

async function finish(tab: Tab, setup: SignSetup, src: number, rect?: number[], field?: number) {
  const info = tab.info.value;
  if (!info) return;
  let target: string | null = null;
  // A PDF made from an Office file lives in the app's cache: the signed one is always a new file.
  if (setup.newFile || info.converted) {
    const stem = baseName(tab.path).replace(/\.[^.]+$/, "");
    target = await saveDialog({
      title: "Save the signed document as",
      defaultPath: tab.path.replace(/[^\\/]+$/, `${stem} (signed).pdf`),
      filters: [{ name: "PDF", extensions: ["pdf"] }],
    });
    if (!target) return;
    // As Save refuses it: a file open in another tab would be replaced under that tab.
    const chosen = target;
    if (!samePath(chosen, tab.path) && tabs.value.some((t) => t !== tab && samePath(t.path, chosen))) {
      showToast(`${baseName(chosen)} is open in Paginaut. Close it first, or choose another name.`, 5000);
      return;
    }
  }
  const flags = SHOW_LABELS | SHOW_TEXT_NAME | (setup.showDate ? SHOW_DATE : 0) | (setup.image ? 0 : SHOW_GRAPHIC_NAME);
  // Linux: the token's PIN is typed here (Windows' drivers ask in their own window); kept for this signature only.
  let pin: string | null = null;
  if (onLinux && setup.cert.hardware && !setup.cert.pinpad && !setup.pfx) {
    // An empty PIN would only use up one of the token's tries.
    let text = `The PIN of the token holding ${setup.cert.name}'s certificate. Tokens lock after a few wrong tries.`;
    while (!pin) {
      pin = await askSecret("Token PIN", text, "PIN", "Sign");
      if (pin === null) return showToast("Not signed.");
      text = "Type the token's PIN first (nothing was sent to the token).";
    }
  }
  const sign = (timestamp: boolean) =>
    invoke<DocInfo>("sign_document", {
      doc: info.docId,
      target,
      opts: {
        cert: setup.pfx ? "PFX" : setup.cert.thumb,
        pfx: setup.pfx ? { path: setup.pfx.path, password: setup.pfx.password } : null,
        timestamp: timestamp ? settings.value.dsc.tsa || DEFAULT_TSA : null,
        page: src,
        rect: rect ?? null,
        field: field ?? null,
        reason: setup.reason,
        location: setup.location,
        image: setup.image,
        flags,
        lock: setup.lock,
        pin,
      },
    });
  showToast(
    !setup.cert.hardware || setup.pfx ? "Signing…" : !onLinux ? "Signing… if your token asks for its PIN, type it in the token's window." : setup.cert.pinpad ? "Signing… type the PIN on the token's keypad." : "Signing…",
    60000,
  );
  await whileSaving(tab, async () => {
    try {
      let saved: DocInfo;
      try {
        saved = await sign(setup.timestamp);
      } catch (e) {
        // Only the timestamp failed (offline, or the service is down): nothing was saved; offer to sign without one.
        const msg = String(e);
        if (!msg.startsWith("TIMESTAMP|")) throw e;
        const r = await ask("Sign without a timestamp?", `${msg.slice(10)} A timestamp proves when you signed and keeps the signature checkable after your certificate expires. You can sign without one.`, [
          { label: "Cancel", value: "cancel" },
          { label: "Sign without it", value: "sign", primary: true },
        ]);
        if (r !== "sign") return showToast("Not signed.");
        if (setup.cert.hardware && !onLinux) showToast("Signing… if your token asks for its PIN again, type it in the token's window.", 60000);
        saved = await sign(false);
      }
      await adoptSaved(tab, saved);
      showToast(`Signed and saved ${baseName(saved.path)}`);
      await loadSignatures(tab);
    } catch (e) {
      showToast(String(e), 7000);
    }
  });
}

// Reason and location are remembered for next time.
function rememberChoices(s: SignSetup) {
  const d = settings.value.dsc;
  updateSettings({ dsc: { ...d, reason: s.reason, location: s.location, showDate: s.showDate, lock: s.lock, newFile: s.newFile, place: s.place, cert: s.pfx ? d.cert : s.cert.thumb, timestamp: s.timestamp } });
}
export const dscDefaults = () => settings.value.dsc;
