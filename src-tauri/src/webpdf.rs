//! Web pages made into PDFs by the system's own browser engine (Convert › Files to PDF, "Browser quality"):
//! WebView2 on Windows, WebKitGTK on Linux, the engines Paginaut's windows already run on. A hidden window loads
//! the page (scripts run, modern CSS, web fonts), prints it to a PDF on A4 and closes, so the extra memory is only
//! held for those few seconds. MuPDF's own HTML layout (engine.convert_file) stays the light default.
//!
//! The page is the user's file but its scripts are not trusted: the window's label matches no capability, and a
//! `file:` page counts as remote to Tauri, so it can't call any command; it can't open windows, download, or go to
//! another page (not even another file beside it: a page could otherwise send the window to a private file of yours
//! and have that printed). Unless `online`, nothing it asks of the internet is fetched (Windows: every web request,
//! its frames' and workers' too, is answered "blocked" before it leaves, and the window is put offline through
//! DevTools as well, its cache unused; Linux: its own browser context with a proxy that goes nowhere), so a saved page
//! doesn't tell a web server it was opened.

use std::sync::atomic::{AtomicU32, Ordering};
use std::sync::mpsc::{channel, Sender};
use std::time::Duration;
use tauri::webview::{NewWindowResponse, PageLoadEvent};
use tauri::{AppHandle, Url, WebviewUrl, WebviewWindowBuilder};

/// Label prefix of the hidden windows (appwindows.rs leaves them out of Paginaut's own windows).
pub const LABEL: &str = "webpdf-";
static NEXT: AtomicU32 = AtomicU32::new(1);

/// A4 in inches (Linux names its paper), and the margin round it.
#[cfg(windows)]
const PAGE: (f64, f64) = (8.27, 11.69);
const MARGIN: f64 = 0.4;
/// How long a page may take to load (then what has come is printed, as a browser would) and to print.
const LOAD: Duration = Duration::from_secs(30);
const PRINT: Duration = Duration::from_secs(120);
/// Time for scripts that run after the page has loaded (and its fonts) to finish drawing.
const SETTLE: Duration = Duration::from_millis(800);

enum Step {
    Loaded,
    Printed(Result<(), String>),
}

/// Whether the hidden window may go to `url`: the page itself and the blank page it starts on, nothing else.
fn allowed(url: &Url, page: &Url) -> bool {
    url.as_str() == "about:blank" || same_file(url, page)
}

/// Whether two `file:` addresses name the same file, however the engine spelled them (percent-encoding, the drive
/// letter's case; Windows names ignore case).
fn same_file(a: &Url, b: &Url) -> bool {
    if a.scheme() != "file" || b.scheme() != "file" {
        return false;
    }
    match (a.to_file_path(), b.to_file_path()) {
        #[cfg(windows)]
        (Ok(x), Ok(y)) => x.to_string_lossy().to_lowercase() == y.to_string_lossy().to_lowercase(),
        #[cfg(not(windows))]
        (Ok(x), Ok(y)) => x == y,
        _ => false,
    }
}

/// Makes `out` (a PDF) from the web page `path`, laid out by the browser engine. `online`: pictures, styles and
/// fonts on the internet are fetched.
pub async fn print(app: &AppHandle, path: &str, out: &str, online: bool) -> Result<(), String> {
    // The browser would print its own "can't reach this page" for a file that isn't there.
    if !std::path::Path::new(path).is_file() {
        return Err(format!("Couldn't find {path}."));
    }
    let page = Url::from_file_path(path).map_err(|_| format!("{path} isn't a file Paginaut can open."))?;
    let label = format!("{LABEL}{}", NEXT.fetch_add(1, Ordering::Relaxed));
    let (tx, rx) = channel::<Step>();
    let loaded = tx.clone();
    let (want, stay) = (page.clone(), page.clone());
    #[allow(unused_mut)]
    let mut b = WebviewWindowBuilder::new(app, &label, WebviewUrl::External(Url::parse("about:blank").unwrap()))
        .title("Paginaut web page")
        .visible(false)
        .focused(false)
        .skip_taskbar(true)
        // Screen layout before printing: a page about as wide as A4 at 96 dpi.
        .inner_size(794.0, 1123.0)
        .on_navigation(move |u| allowed(u, &stay))
        .on_new_window(|_, _| NewWindowResponse::Deny)
        .on_download(|_, _| false)
        .on_page_load(move |_, p| {
            if p.event() == PageLoadEvent::Finished && same_file(p.url(), &want) {
                let _ = loaded.send(Step::Loaded);
            }
        });
    #[cfg(target_os = "linux")]
    {
        // Its own context (cookies, cache and the proxy stay with it), in the temp folder (private to the user,
        // lib.rs private_temp). One per mode: WebKit keeps a context's proxy for every page built on it, so an
        // online conversion beside an offline one (another window) must not share the offline one's.
        b = b.data_directory(std::env::temp_dir().join(if online { "paginaut-webpdf-online" } else { "paginaut-webpdf" }));
        if !online {
            b = b.proxy_url(Url::parse("http://127.0.0.1:9").unwrap());
        }
    }
    let win = b.build().map_err(|e| format!("Couldn't start the browser engine: {e}"))?;
    let done = run(&win, &page, out, online, tx, rx).await;
    let _ = win.destroy();
    if done.is_err() {
        let _ = std::fs::remove_file(out);
    }
    done
}

async fn run(win: &tauri::WebviewWindow, page: &Url, out: &str, online: bool, tx: Sender<Step>, rx: std::sync::mpsc::Receiver<Step>) -> Result<(), String> {
    #[cfg(windows)]
    prepare(win, online)?;
    let _ = online;
    win.navigate(page.clone()).map_err(|e| e.to_string())?;
    let rx = tauri::async_runtime::spawn_blocking(move || -> Result<std::sync::mpsc::Receiver<Step>, String> {
        loop {
            match rx.recv_timeout(LOAD) {
                Ok(Step::Loaded) => break,
                Ok(Step::Printed(_)) => {}
                // Still waiting for something (a slow server): print what's there.
                Err(_) => break,
            }
        }
        std::thread::sleep(SETTLE);
        Ok(rx)
    })
    .await
    .map_err(|e| e.to_string())??;
    start_print(win, out, tx)?;
    tauri::async_runtime::spawn_blocking(move || loop {
        match rx.recv_timeout(PRINT) {
            Ok(Step::Printed(r)) => return r,
            Ok(Step::Loaded) => {}
            Err(_) => return Err("The browser engine didn't finish the PDF.".into()),
        }
    })
    .await
    .map_err(|e| e.to_string())?
}

/// DevTools calls made before the page loads: the browser's cache is left alone (a picture an online conversion
/// fetched isn't reused offline, and the page's files aren't kept in Paginaut's own profile), and unless `online`
/// the window goes offline, as DevTools' "Offline" does: nothing it asks of the network (pictures, styles, fonts,
/// scripts, fetches, WebSockets) leaves the computer; its own file and the files beside it still load.
#[cfg(windows)]
fn prepare(win: &tauri::WebviewWindow, online: bool) -> Result<(), String> {
    let mut calls = vec![("Network.enable", "{}"), ("Network.setCacheDisabled", r#"{"cacheDisabled":true}"#)];
    if !online {
        calls.push(("Network.emulateNetworkConditions", r#"{"offline":true,"latency":0,"downloadThroughput":-1,"uploadThroughput":-1}"#));
    }
    let (tx, rx) = channel::<Result<(), String>>();
    win.with_webview(move |w| match unsafe { w.controller().CoreWebView2() } {
        Ok(core) => {
            if !online {
                if let Err(e) = unsafe { block_web(&core, &w.environment()) } {
                    let _ = tx.send(Err(e.to_string()));
                    return;
                }
            }
            devtools(core, calls, tx)
        }
        Err(e) => {
            let _ = tx.send(Err(e.to_string()));
        }
    })
    .map_err(|e| e.to_string())?;
    rx.recv_timeout(Duration::from_secs(10))
        .map_err(|_| "The browser engine didn't answer.".to_string())?
        .map_err(|e| format!("Couldn't keep the page offline: {e}"))
}

/// Answers every web request of the page, its frames (a site in an iframe runs in a process of its own, which
/// DevTools' offline doesn't reach) and its workers with "blocked", before it leaves the computer. `file:` requests
/// (the page and the files beside it) aren't touched.
#[cfg(windows)]
unsafe fn block_web(
    core: &webview2_com::Microsoft::Web::WebView2::Win32::ICoreWebView2,
    env: &webview2_com::Microsoft::Web::WebView2::Win32::ICoreWebView2Environment,
) -> windows_core::Result<()> {
    use webview2_com::Microsoft::Web::WebView2::Win32::{
        ICoreWebView2_22, COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL, COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_ALL,
    };
    use webview2_com::WebResourceRequestedEventHandler;
    use windows_core::{Interface, HSTRING, PWSTR};
    let env = env.clone();
    let handler = WebResourceRequestedEventHandler::create(Box::new(move |_, args| {
        let Some(args) = args else { return Ok(()) };
        let mut uri = PWSTR::null();
        args.Request()?.Uri(&mut uri)?;
        let text = webview2_com::take_pwstr(uri);
        let scheme = text.split(':').next().unwrap_or("").to_ascii_lowercase();
        if matches!(scheme.as_str(), "http" | "https" | "ws" | "wss" | "ftp") {
            let blocked = env.CreateWebResourceResponse(None, 403, &HSTRING::from("Blocked"), &HSTRING::new())?;
            args.SetResponse(&blocked)?;
        }
        Ok(())
    }));
    let mut token = 0i64;
    core.add_WebResourceRequested(&handler, &mut token)?;
    let all = HSTRING::from("*");
    match core.cast::<ICoreWebView2_22>() {
        Ok(c) => c.AddWebResourceRequestedFilterWithRequestSourceKinds(&all, COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL, COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_ALL),
        // An older WebView2: the page and its same-process frames (DevTools' offline still covers the page).
        Err(_) => core.AddWebResourceRequestedFilter(&all, COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL),
    }
}

/// Makes the DevTools `calls` one after another; `done` hears the first error or, at the end, Ok.
#[cfg(windows)]
fn devtools(core: webview2_com::Microsoft::Web::WebView2::Win32::ICoreWebView2, mut calls: Vec<(&'static str, &'static str)>, done: Sender<Result<(), String>>) {
    use webview2_com::CallDevToolsProtocolMethodCompletedHandler;
    use windows_core::HSTRING;
    if calls.is_empty() {
        let _ = done.send(Ok(()));
        return;
    }
    let (method, params) = calls.remove(0);
    let (next, d) = (core.clone(), done.clone());
    let handler = CallDevToolsProtocolMethodCompletedHandler::create(Box::new(move |hr, _| {
        match hr {
            Ok(()) => devtools(next, calls, d),
            Err(e) => {
                let _ = d.send(Err(e.to_string()));
            }
        }
        Ok(())
    }));
    if let Err(e) = unsafe { core.CallDevToolsProtocolMethod(&HSTRING::from(method), &HSTRING::from(params), &handler) } {
        let _ = done.send(Err(e.to_string()));
    }
}

#[cfg(windows)]
fn start_print(win: &tauri::WebviewWindow, out: &str, tx: Sender<Step>) -> Result<(), String> {
    let out = windows_core::HSTRING::from(out);
    win.with_webview(move |w| {
        let r = unsafe {
            use webview2_com::Microsoft::Web::WebView2::Win32::{ICoreWebView2Environment6, ICoreWebView2_7};
            use webview2_com::PrintToPdfCompletedHandler;
            use windows_core::Interface;
            let tx2 = tx.clone();
            (|| -> windows_core::Result<()> {
                let core: ICoreWebView2_7 = w.controller().CoreWebView2()?.cast()?;
                let s = w.environment().cast::<ICoreWebView2Environment6>()?.CreatePrintSettings()?;
                s.SetPageWidth(PAGE.0)?;
                s.SetPageHeight(PAGE.1)?;
                for set in [s.SetMarginTop(MARGIN), s.SetMarginBottom(MARGIN), s.SetMarginLeft(MARGIN), s.SetMarginRight(MARGIN)] {
                    set?;
                }
                s.SetShouldPrintBackgrounds(true)?;
                s.SetShouldPrintHeaderAndFooter(false)?;
                let handler = PrintToPdfCompletedHandler::create(Box::new(move |hr, ok| {
                    let r = match hr {
                        Err(e) => Err(e.to_string()),
                        Ok(()) if !ok => Err("The browser engine couldn't write the PDF.".into()),
                        Ok(()) => Ok(()),
                    };
                    let _ = tx2.send(Step::Printed(r));
                    Ok(())
                }));
                core.PrintToPdf(&out, &s, &handler)
            })()
        };
        if let Err(e) = r {
            let _ = tx.send(Step::Printed(Err(e.to_string())));
        }
    })
    .map_err(|e| e.to_string())
}

#[cfg(target_os = "linux")]
fn start_print(win: &tauri::WebviewWindow, out: &str, tx: Sender<Step>) -> Result<(), String> {
    let uri = Url::from_file_path(out).map_err(|_| format!("{out} isn't a place to save to."))?.to_string();
    win.with_webview(move |w| {
        use std::{cell::RefCell, rc::Rc};
        use webkit2gtk::{PrintOperation, PrintOperationExt};
        let op = PrintOperation::new(&w.inner());
        let settings = gtk::PrintSettings::new();
        // GTK's file printer, by the name GTK gives it in the user's language ("In Datei drucken"…): WebKit looks the
        // printer up by name, and the English one isn't there on other desktops.
        settings.set_printer(&gtk::glib::dgettext(Some("gtk30"), "Print to File"));
        settings.set("output-file-format", Some("pdf"));
        settings.set("output-uri", Some(&uri));
        let setup = gtk::PageSetup::new();
        setup.set_paper_size(&gtk::PaperSize::new(Some("iso_a4")));
        let mm = MARGIN * 25.4;
        setup.set_top_margin(mm, gtk::Unit::Mm);
        setup.set_bottom_margin(mm, gtk::Unit::Mm);
        setup.set_left_margin(mm, gtk::Unit::Mm);
        setup.set_right_margin(mm, gtk::Unit::Mm);
        op.set_print_settings(&settings);
        op.set_page_setup(&setup);
        // The operation is kept until it's finished (one of the two signals lets it go).
        let keep = Rc::new(RefCell::new(Some(op.clone())));
        let (k, t) = (keep.clone(), tx.clone());
        op.connect_failed(move |_, e| {
            let _ = t.send(Step::Printed(Err(e.to_string())));
            k.borrow_mut().take();
        });
        op.connect_finished(move |_| {
            let _ = tx.send(Step::Printed(Ok(())));
            keep.borrow_mut().take();
        });
        op.print();
    })
    .map_err(|e| e.to_string())
}

#[cfg(not(any(windows, target_os = "linux")))]
fn start_print(_: &tauri::WebviewWindow, _: &str, _: Sender<Step>) -> Result<(), String> {
    Err("Browser-quality conversion isn't available here.".into())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn stays_on_the_page() {
        #[cfg(windows)]
        let (page, same, other) = ("file:///C:/a/My%20page.html", "file:///c:/A/my%20PAGE.html#top", "file:///C:/Users/me/.ssh/id_rsa");
        #[cfg(not(windows))]
        let (page, same, other) = ("file:///home/me/My%20page.html", "file:///home/me/My%20page.html#top", "file:///home/me/.ssh/id_rsa");
        let page = Url::parse(page).unwrap();
        for ok in [page.as_str(), same, "about:blank"] {
            assert!(allowed(&Url::parse(ok).unwrap(), &page), "{ok}");
        }
        for no in [other, "data:text/html,x", "blob:null/1", "https://example.com/", "http://127.0.0.1/", "ftp://x/", "tauri://localhost/"] {
            assert!(!allowed(&Url::parse(no).unwrap(), &page), "{no}");
        }
    }
}
