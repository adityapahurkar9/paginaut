// The real app (Windows) driven from a test: started on copies of files, with your settings set aside, and closed after.
// Used by app-test.mjs and functions-test.mjs.
//   const app = await startApp(exe, files, tmp)     then app.ev("return ..."), app.command("Watermark"), app.stop()
// Paginaut's settings, recent files and error log are moved to `tmp` while it runs and put back by stop(): whoever
// starts it must call stop() in a finally. Paginaut mustn't be running: a second one would hand its files to the first.
import { spawn, execSync } from "node:child_process";
import fs from "node:fs";
import path from "node:path";

export const port = 9334;
export const wait = (ms) => new Promise((r) => setTimeout(r, ms));

export function mustNotRun() {
  if (/paginaut\.exe/i.test(execSync("tasklist").toString())) {
    console.error("Paginaut is running: close it first.");
    process.exit(2);
  }
}

/** The app's window over the DevTools protocol. */
export async function connect(which = () => true) {
  for (let i = 0; i < 120; i++) {
    try {
      const page = (await (await fetch(`http://127.0.0.1:${port}/json`)).json()).find((t) => t.type === "page" && !t.url.startsWith("edge://") && which(t));
      if (page) {
        const ws = new WebSocket(page.webSocketDebuggerUrl);
        await new Promise((r, no) => (ws.addEventListener("open", r), ws.addEventListener("error", no)));
        return ws;
      }
    } catch {}
    await wait(250);
  }
  throw new Error("the app didn't start");
}
// Runs in the page: failing and slow writes, and ways to press things.
const helpers = () => {
  const real = window.fetch.bind(window);
  const T = (window.T = { calls: [], fail: false, slow: 0, refuse: false });
  const answer = (v, bad) => new Response(JSON.stringify(v), { headers: { "Tauri-Response": bad ? "error" : "ok", "content-type": "application/json" } });
  window.fetch = async (u, o) => {
    const s = String(u?.url ?? u);
    if (!s.includes("ipc.localhost")) return real(u, o);
    const c = decodeURIComponent(s.split("/").pop());
    T.calls.push(c);
    if (c === "edit_text" || c === "annot_edit") {
      if (T.slow) await new Promise((r) => setTimeout(r, T.slow));
      if (T.fail) return answer("test failure", true);
    }
    if (/^save_/.test(c) && T.gate) {
      await T.gate;
      const r = await real(u, o);
      setTimeout(T.done, 700);
      return r;
    }
    if (/^save_/.test(c) && T.slowSave) await new Promise((r) => setTimeout(r, T.slowSave));
    if (c === "plugin:dialog|save") return answer(T.saveTo ?? null);
    if (c === "plugin:dialog|open") return answer(T.pickTo ?? null);
    if (c === "signatures" && T.sigs) {
      await new Promise((r) => setTimeout(r, T.sigs.slow ?? 0));
      if (T.sigs.fail) return answer("test failure", true);
      const list = await (await real(u, o)).json();
      return answer([...list, ...(T.sigs.more ?? []).map((m) => ({ ...list[0], ...m }))]);
    }
    if (c === "widget_set" && T.refuse) return answer({ accepted: false, changed: false });
    return real(u, o);
  };
  T.w = (ms) => new Promise((r) => setTimeout(r, ms));
  T.shown = (sel) => [...document.querySelectorAll(sel)].filter((e) => e.getClientRects().length && e.closest("[hidden]") === null && e.checkVisibility());
  T.tab = (n) => [...document.querySelectorAll(".tab[data-tab]")].find((t) => t.innerText.includes(n));
  T.tabs = () => [...document.querySelectorAll(".tab[data-tab]")].map((t) => t.innerText.trim());
  T.close = async (n) => (T.tab(n).querySelector("button,.x,[title^=Close]").click(), await T.w(900));
  T.press = async (t) => {
    const b = T.shown("button").find((b) => b.innerText.trim() === t);
    b?.click();
    await T.w(500);
    return !!b;
  };
  T.asks = () => T.shown("button").map((b) => b.innerText.trim()).filter((t) => /^(Stay open|Close without it|Don.t save|Cancel)$/.test(t)).join();
  T.toast = () => [...document.querySelectorAll(".toast")].map((t) => t.innerText).join(" | ");
  T.save = async (ms = 1200) => {
    T.calls.length = 0;
    (document.activeElement ?? document.body).dispatchEvent(new KeyboardEvent("keydown", { key: "s", code: "KeyS", ctrlKey: true, bubbles: true, cancelable: true }));
    await T.w(ms);
    return T.calls.includes("save") || T.calls.some((c) => /^save/.test(c));
  };
  /** Saves, and keeps the file from being written until T.letGo(), which waits until the tab shows it. */
  T.hold = async () => {
    T.gate = new Promise((r) => (T.open = r));
    T.written = new Promise((r) => (T.done = r));
    await T.save(300);
  };
  T.letGo = async () => (T.open(), await Promise.race([T.written, T.w(8000)]), (T.gate = null), await T.w(500));
  T.of = (n) => T.tab(n)?.querySelector(".dot") ? "unsaved" : "saved";
  T.pages = () => T.shown(".pagebox")[0]?.innerText.trim();
  T.boxes = (sel) => T.shown(sel).map((b) => b.value ?? b.innerText);
  T.words = async (name) => {
    const doc = await __TAURI_INTERNALS__.invoke("open_document", { path: T.paths.find((p) => p.endsWith(name)) }).catch((e) => String(e));
    if (typeof doc === "string") return doc;
    const paras = await __TAURI_INTERNALS__.invoke("paragraphs", { doc: doc.docId, page: 0 });
    void __TAURI_INTERNALS__.invoke("close_document", { doc: doc.docId });
    return paras.map((p) => p.t).join(" ¶ ");
  };
  T.at = (sel, i = 0) => {
    const e = T.shown(sel).filter((e) => { const r = e.getBoundingClientRect(); return r.top > 130 && r.bottom < innerHeight - 40; })[i];
    if (!e) return null;
    const r = e.getBoundingClientRect();
    return [Math.round(r.x + Math.min(30, r.width / 2)), Math.round(r.y + r.height / 2)];
  };
  return "ready";
};

export async function startApp(exe, files, tmp) {
  // What Paginaut keeps outside its browser profile: moved aside, so that it starts as new, and put back at the end.
  const kept = [
    [path.join(process.env.APPDATA, "app.paginaut.reader"), "storage.json"],
    [path.join(process.env.APPDATA, "app.paginaut.reader"), "window.json"],
    [path.join(process.env.LOCALAPPDATA, "app.paginaut.reader/logs"), "running"],
    [path.join(process.env.LOCALAPPDATA, "app.paginaut.reader/logs"), "paginaut.log"],
  ].map(([dir, name]) => ({ from: path.join(dir, name), to: path.join(tmp, `kept-${name}`) }));
  console.log(`(your settings are kept in ${tmp} meanwhile)`);
  for (const k of kept) if (fs.existsSync(k.from)) fs.copyFileSync(k.from, k.to), fs.rmSync(k.from);
  // What the user made themselves stays where it is while the app runs (nothing's lost if this is stopped); put back as it was.
  for (const name of ["signatures.dat", "shelf-index.json"]) {
    const k = { from: path.join(process.env.APPDATA, "app.paginaut.reader", name), to: path.join(tmp, `kept-${name}`) };
    if (fs.existsSync(k.from)) fs.copyFileSync(k.from, k.to);
    kept.push(k);
  }
  const putBack = () => {
    for (const k of kept) fs.existsSync(k.to) ? fs.copyFileSync(k.to, k.from) : fs.rmSync(k.from, { force: true });
  };
  const app = spawn(exe, files, {
    env: { ...process.env, WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS: `--remote-debugging-port=${port} --mute-audio`, WEBVIEW2_USER_DATA_FOLDER: path.join(tmp, "profile") },
    stdio: "ignore",
  });
  const stop = async () => {
    // Its own process and the ones it started, nothing else.
    try {
      execSync(`taskkill /PID ${app.pid} /T /F`, { stdio: "ignore" });
    } catch {}
    await wait(800);
    putBack();
  };
  try {
    return { ...(await drive(app, files)), stop };
  } catch (e) {
    await stop();
    throw e;
  }
}

/** The ways to use the app's window: `ev` runs in the page (with T, above), the others are real mouse and keyboard input. */
async function drive(app, files) {
  const ws = await connect();
  let seq = 0;
  const pending = new Map();
  ws.addEventListener("message", (m) => {
    const msg = JSON.parse(m.data);
    pending.get(msg.id)?.(msg);
    pending.delete(msg.id);
  });
  // The app gone (closed by someone, or crashed): said, instead of waiting for answers for ever.
  let gone = null;
  app.on("exit", (code, signal) => (gone ??= `the app ended by itself (${signal ?? `0x${(code >>> 0).toString(16)}`})`));
  ws.addEventListener("close", () => setTimeout(() => {
    gone ??= "the app's window closed";
    for (const r of pending.values()) r({ gone });
    pending.clear();
  }, 500));
  const send = async (method, params = {}) => {
    const r = gone ? { gone } : await new Promise((r) => (pending.set(++seq, r), ws.send(JSON.stringify({ id: seq, method, params }))));
    if (r.gone) throw new Error(r.gone);
    return r;
  };
  const ev = async (body) => {
    const r = await send("Runtime.evaluate", { expression: `(async()=>{${body}})()`, awaitPromise: true, returnByValue: true });
    if (r.result?.exceptionDetails) throw new Error(r.result.exceptionDetails.exception?.description ?? "error in the page");
    return r.result?.result?.value;
  };
  const mouse = (type, [x, y], buttons = 1) => send("Input.dispatchMouseEvent", { type, x, y, button: "left", buttons, clickCount: 1 });
  const click = async (at) => {
    await mouse("mouseMoved", at, 0);
    await mouse("mousePressed", at);
    await mouse("mouseReleased", at, 0);
    await wait(600);
  };
  const go = async (name) => {
    await click(await ev(`T.tab('${name}').scrollIntoView({ inline: 'center' }); await T.w(200); const r = T.tab('${name}').getBoundingClientRect(); return [Math.round(r.x + 40), Math.round(r.y + r.height / 2)]`));
    const now = await ev("return document.querySelector('.tab.active,.tab[aria-selected=true],.tab.on')?.innerText.trim() ?? '?'");
    if (process.env.SHOT && !now.includes(name)) fs.writeFileSync(process.env.SHOT, Buffer.from((await send("Page.captureScreenshot", { format: "png" })).result.data, "base64"));
    if (now !== "?" && !now.includes(name)) throw new Error(`${name} isn't the tab shown (${now})`);
    await wait(300);
  };
  const type = async (text) => (await send("Input.insertText", { text }), await wait(150));
  const drag = async (a, b) => {
    await mouse("mouseMoved", a, 0);
    await mouse("mousePressed", a);
    for (let i = 1; i <= 5; i++) await mouse("mouseMoved", [a[0] + ((b[0] - a[0]) * i) / 5, a[1] + ((b[1] - a[1]) * i) / 5]);
    await mouse("mouseReleased", b, 0);
    await wait(700);
  };
  for (let i = 0; i < 60 && !(await ev(`return document.querySelectorAll('.tab[data-tab]').length === ${files.length}`)); i++) await wait(250);
  await wait(1500);
  await ev(`(${helpers})(); T.paths = ${JSON.stringify(files)}`);

  /** Runs a command from the palette. */
  const command = async (name) => {
    await ev("document.body.dispatchEvent(new KeyboardEvent('keydown', { key: 'k', code: 'KeyK', ctrlKey: true, bubbles: true, cancelable: true })); await T.w(300)");
    await type(name);
    await send("Input.dispatchKeyEvent", { type: "keyDown", key: "Enter", code: "Enter", windowsVirtualKeyCode: 13 });
    await wait(400);
  };
  return { ws, send, ev, mouse, click, go, type, drag, command, gone: () => gone };
}
