//! How the window was when Paginaut was last closed: maximized, full screen or a window, and that window's size and
//! place. Kept in window.json in the app's data folder, so the next start opens the same way (or as Settings › General ›
//! "Open Paginaut" says). A window that has no size to go back to (the first start) takes up part of the screen: 70 %
//! unless the settings say otherwise.
//!
//! Each window is looked at as it's moved and resized: once it's gone there's nothing left to ask. What's remembered is
//! written when it goes into the background, closes, or changes between the three; the last window to close has the last
//! word.

use parking_lot::Mutex;
use serde::{Deserialize, Serialize};
use std::collections::HashMap;
use tauri::{AppHandle, Manager, PhysicalPosition, PhysicalSize, WebviewWindow, Window};

/// A window that's neither maximized nor full screen: its top-left on the screen (physical pixels) and its size (logical
/// pixels, so that it's as large on a monitor with another scale).
#[derive(Serialize, Deserialize, Clone, Copy, PartialEq, Debug)]
pub struct Bounds {
    x: i32,
    y: i32,
    w: f64,
    h: f64,
}

#[derive(Serialize, Deserialize, Clone, Copy, PartialEq, Default, Debug)]
#[serde(default)]
pub struct State {
    /// The window's own size, also while it's maximized or full screen (what it goes back to).
    bounds: Option<Bounds>,
    pub maximized: bool,
    pub fullscreen: bool,
}

#[derive(Clone, Copy, Default)]
struct Seen {
    state: State,
    /// Full screen only because of Book mode: the next start doesn't open in Book mode, so not full screen either.
    book: bool,
}

#[derive(Default)]
pub struct WinStates {
    seen: Mutex<HashMap<String, Seen>>,
    written: Mutex<Option<State>>,
}

/// Settings › General › "Open Paginaut".
#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Start {
    Last,
    Maximized,
    Window,
}

/// What the settings say about opening (store.ts: `startWindow`, `startSize`, `startPercent`).
#[derive(Clone, Copy, PartialEq, Debug)]
pub struct Opening {
    pub start: Start,
    /// "In a window": always `part` of the screen, instead of the size it last had.
    pub by_part: bool,
    /// How much of the screen (its width and its height, without the taskbar) a window takes up when it has no size of
    /// its own: 0.3 to 1.
    pub part: f64,
}

impl Opening {
    pub fn from_settings(settings: Option<&serde_json::Value>) -> Opening {
        let of = |k: &str| settings.and_then(|s| s.get(k));
        let start = match of("startWindow").and_then(|v| v.as_str()) {
            Some("maximized") => Start::Maximized,
            Some("window") => Start::Window,
            _ => Start::Last,
        };
        Opening {
            start,
            by_part: start == Start::Window && of("startSize").and_then(|v| v.as_str()) == Some("percent"),
            part: of("startPercent").and_then(|v| v.as_f64()).unwrap_or(70.0).clamp(30.0, 100.0) / 100.0,
        }
    }

    /// How the first window opens, given how the last one closed.
    fn apply(self, last: State) -> State {
        match self.start {
            Start::Last => last,
            Start::Maximized => State { maximized: true, fullscreen: false, ..last },
            Start::Window => State { maximized: false, fullscreen: false, ..last },
        }
    }
}

/// `part` of a screen, in logical pixels: not below the window's smallest size (tauri.conf.json), nor more than fits.
fn part_of((area, scale): &Screen, part: f64) -> (f64, f64) {
    let of = |whole: f64, least: f64| (whole / scale * part).max(least).min(whole / scale).round();
    (of(area[2], 560.0), of(area[3], 400.0))
}

/// The size of a window that has none of its own, on the screen `win` is on (logical pixels).
pub fn usual_size(win: &WebviewWindow, part: f64) -> Option<(f64, f64)> {
    Some(part_of(&screen_of(win)?, part))
}

fn screen_of(win: &WebviewWindow) -> Option<Screen> {
    let m = win.current_monitor().ok().flatten().or_else(|| win.primary_monitor().ok().flatten())?;
    Some((area(&m), m.scale_factor()))
}

fn file(app: &AppHandle) -> Option<std::path::PathBuf> {
    Some(app.path().app_data_dir().ok()?.join("window.json"))
}

/// How the first window opens.
pub fn at_start(app: &AppHandle, opening: Opening) -> State {
    let last = file(app).and_then(|f| std::fs::read_to_string(f).ok()).and_then(|t| serde_json::from_str(&t).ok()).unwrap_or_default();
    opening.apply(last)
}

/// A screen's area without the taskbar (x, y, width, height in physical pixels) and its scale.
type Screen = ([f64; 4], f64);

/// Where a remembered window goes (physical pixels), or None when its title bar wouldn't be within reach: the monitor it
/// was on is gone, or its resolution changed.
fn place(b: Bounds, screens: &[Screen]) -> Option<(PhysicalPosition<i32>, PhysicalSize<u32>)> {
    if !(b.w.is_finite() && b.h.is_finite() && b.w > 0.0 && b.h > 0.0) {
        return None;
    }
    // How much of the title bar is on a screen, across.
    let across = |&([x, y, w, h], scale): &Screen| {
        let (left, top) = (b.x as f64, b.y as f64);
        let in_height = top >= y - 16.0 * scale && top + 40.0 * scale <= y + h;
        if in_height { ((left + b.w * scale).min(x + w) - left.max(x)) / scale } else { 0.0 }
    };
    let screen = screens.iter().max_by(|a, b| across(a).total_cmp(&across(b)))?;
    if across(screen) < 160.0 {
        return None;
    }
    let ([_, _, sw, sh], scale) = *screen;
    let size = PhysicalSize::new((b.w * scale).min(sw).round() as u32, (b.h * scale).min(sh).round() as u32);
    Some((PhysicalPosition::new(b.x, b.y), size))
}

/// Puts a window that isn't shown yet where it was, or, without a place to go back to, in the middle of the screen;
/// maximized if it was (it shows that way at once). Full screen waits until it's shown: the page asks for it then
/// (main.tsx).
pub fn arrange(win: &WebviewWindow, state: State, opening: Opening) {
    let screens: Vec<Screen> = win.available_monitors().unwrap_or_default().iter().map(|m| (area(m), m.scale_factor())).collect();
    let spot = state.bounds.and_then(|b| place(b, &screens));
    if let Some((pos, size)) = spot {
        // The place first: on a monitor with another scale, the move changes the size.
        let _ = win.set_position(pos);
        let _ = win.set_size(size);
    }
    if opening.by_part || spot.is_none() {
        // (On the monitor it was on, when that's still there.)
        if let Some(screen) = screen_of(win) {
            let ([x, y, w, h], scale) = screen;
            let (pw, ph) = part_of(&screen, opening.part);
            let _ = win.set_size(PhysicalSize::new((pw * scale).round() as u32, (ph * scale).round() as u32));
            // (Its size with the invisible edges it's resized by, as its position counts them.)
            if let Ok(o) = win.outer_size() {
                let _ = win.set_position(PhysicalPosition::new((x + (w - o.width as f64) / 2.0) as i32, (y + (h - o.height as f64) / 2.0) as i32));
            }
        }
    }
    if state.maximized {
        let _ = win.maximize();
    }
    // What it goes back to is known from the start, also if it's never anything but maximized.
    win.state::<WinStates>().seen.lock().insert(win.label().to_owned(), Seen { state, book: false });
}

fn area(m: &tauri::Monitor) -> [f64; 4] {
    let a = m.work_area();
    [a.position.x as f64, a.position.y as f64, a.size.width as f64, a.size.height as f64]
}

/// Takes note of how a window is now. (No lock is held while the window is asked: it answers on the UI thread.)
fn look(win: &Window) {
    if !win.is_visible().unwrap_or(false) || win.is_minimized().unwrap_or(true) {
        return;
    }
    let (Ok(fullscreen), Ok(maximized)) = (win.is_fullscreen(), win.is_maximized()) else { return };
    let bounds = if fullscreen || maximized { None } else { bounds_now(win) };
    let states = win.state::<WinStates>();
    let changed = {
        let mut seen = states.seen.lock();
        let s = seen.entry(win.label().to_owned()).or_default();
        let before = s.state;
        s.state.fullscreen = fullscreen;
        // Full screen over a maximized window: it's maximized again after.
        if !fullscreen {
            s.state.maximized = maximized;
        }
        s.state.bounds = bounds.or(before.bounds);
        (before.fullscreen, before.maximized) != (s.state.fullscreen, s.state.maximized)
    };
    if changed {
        save(win.app_handle(), win.label());
    }
}

fn bounds_now(win: &Window) -> Option<Bounds> {
    let (pos, size, scale) = (win.outer_position().ok()?, win.inner_size().ok()?, win.scale_factor().ok()?);
    // On its way into or out of full screen or maximized, a window is briefly as large as the screen and says it's
    // neither: that isn't a size to go back to.
    let [_, _, w, h] = area(&win.current_monitor().ok()??);
    if size.width as f64 >= w && size.height as f64 >= h {
        return None;
    }
    Some(Bounds { x: pos.x, y: pos.y, w: size.width as f64 / scale, h: size.height as f64 / scale })
}

/// Writes how window `label` is, if that's not what the file has.
pub fn save(app: &AppHandle, label: &str) {
    let states = app.state::<WinStates>();
    let Some(Seen { mut state, book }) = states.seen.lock().get(label).copied() else { return };
    state.fullscreen &= !book;
    let mut written = states.written.lock();
    if *written == Some(state) {
        return;
    }
    let Some(file) = file(app) else { return };
    let write = || -> std::io::Result<()> {
        if let Some(dir) = file.parent() {
            std::fs::create_dir_all(dir)?;
        }
        // Whole or not at all.
        let tmp = file.with_extension("tmp");
        std::fs::write(&tmp, serde_json::to_vec(&state)?)?;
        std::fs::rename(&tmp, &file)
    };
    match write() {
        Ok(()) => *written = Some(state),
        Err(e) => crate::errlog::write("app", &format!("The window's size wasn't remembered: {e}")),
    }
}

pub fn on_window_event(win: &Window, event: &tauri::WindowEvent) {
    use tauri::WindowEvent::*;
    match event {
        Resized(_) | Moved(_) | Focused(true) | CloseRequested { .. } => look(win),
        Focused(false) => {
            look(win);
            save(win.app_handle(), win.label());
        }
        Destroyed => {
            save(win.app_handle(), win.label());
            win.state::<WinStates>().seen.lock().remove(win.label());
        }
        _ => {}
    }
}

/// Book mode puts this window in full screen, or has taken it out again (modes.ts).
#[tauri::command]
pub fn window_book(window: WebviewWindow, on: bool) {
    window.state::<WinStates>().seen.lock().entry(window.label().to_owned()).or_default().book = on;
}

#[cfg(test)]
mod tests {
    use super::*;

    const B: Bounds = Bounds { x: 100, y: 50, w: 1000.0, h: 700.0 };
    const SCREEN: Screen = ([0.0, 0.0, 1920.0, 1040.0], 1.0);

    #[test]
    fn the_setting_decides() {
        let last = State { bounds: Some(B), maximized: true, fullscreen: true };
        let of = |v: serde_json::Value| Opening::from_settings(Some(&v)).apply(last);
        assert_eq!(Opening::from_settings(None).apply(last), last);
        assert_eq!(of(serde_json::json!({ "startWindow": "last" })), last);
        assert_eq!(of(serde_json::json!({ "startWindow": "maximized" })), State { fullscreen: false, ..last });
        assert_eq!(of(serde_json::json!({ "startWindow": "window" })), State { bounds: Some(B), maximized: false, fullscreen: false });
    }

    #[test]
    fn part_of_the_screen() {
        let of = |v: serde_json::Value| Opening::from_settings(Some(&v));
        assert_eq!(Opening::from_settings(None), Opening { start: Start::Last, by_part: false, part: 0.7 });
        assert_eq!(of(serde_json::json!({ "startWindow": "window", "startSize": "percent", "startPercent": 50 })), Opening { start: Start::Window, by_part: true, part: 0.5 });
        // The percentage is for "In a window" only, and never nonsense.
        assert!(!of(serde_json::json!({ "startWindow": "last", "startSize": "percent" })).by_part);
        assert_eq!(of(serde_json::json!({ "startPercent": 900 })).part, 1.0);
        assert_eq!(of(serde_json::json!({ "startPercent": "x" })).part, 0.7);
        assert_eq!(part_of(&([0.0, 0.0, 1920.0, 1152.0], 1.0), 0.7), (1344.0, 806.0));
        // A 1920 x 1080 laptop at 150 %: it fits.
        assert_eq!(part_of(&([0.0, 0.0, 1920.0, 1008.0], 1.5), 0.7), (896.0, 470.0));
        // Not smaller than a window can be, nor larger than the screen.
        assert_eq!(part_of(&([0.0, 0.0, 1000.0, 700.0], 1.0), 0.3), (560.0, 400.0));
        assert_eq!(part_of(&([0.0, 0.0, 500.0, 300.0], 1.0), 0.3), (500.0, 300.0));
    }

    #[test]
    fn a_window_goes_back_where_it_was() {
        assert_eq!(place(B, &[SCREEN]), Some((PhysicalPosition::new(100, 50), PhysicalSize::new(1000, 700))));
        // On a second monitor at 150 %, left of the first.
        let left: Screen = ([-2880.0, 0.0, 2880.0, 1560.0], 1.5);
        let b = Bounds { x: -2000, ..B };
        assert_eq!(place(b, &[SCREEN, left]), Some((PhysicalPosition::new(-2000, 50), PhysicalSize::new(1500, 1050))));
        // That monitor unplugged: not out of sight.
        assert_eq!(place(b, &[SCREEN]), None);
    }

    #[test]
    fn a_window_out_of_reach_is_not_used() {
        assert_eq!(place(Bounds { x: 1850, ..B }, &[SCREEN]), None);
        assert_eq!(place(Bounds { y: 1030, ..B }, &[SCREEN]), None);
        assert_eq!(place(Bounds { y: -300, ..B }, &[SCREEN]), None);
        assert_eq!(place(Bounds { w: 0.0, ..B }, &[SCREEN]), None);
        assert_eq!(place(B, &[]), None);
        // Larger than the screen is now: made to fit.
        assert_eq!(place(Bounds { x: 0, y: 0, w: 3000.0, h: 2000.0 }, &[SCREEN]).unwrap().1, PhysicalSize::new(1920, 1040));
    }
}
