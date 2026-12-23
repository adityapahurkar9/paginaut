//! Paginaut on the command line: `paginaut-cli <command> …` (Windows: a small console program beside the app
//! that runs `paginaut.exe --cli …`; Linux: `paginaut --cli …`). The same engine as the app, without a window.
//! Built for terminals and for AI agents: every command takes `--json` and answers with one JSON object, and the
//! exit code says what happened (0 done, 1 failed, 2 wrong usage, 3 a password is needed or wrong).

use crate::engine::{DocInfo, Engine, InsertSource, Part, Protection, SaveOptions};
use serde_json::{json, Value};
use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::sync::Arc;

const USAGE: &str = "\
Paginaut command line

Usage: paginaut-cli <command> <file> [options]

Reading
  info <file>                      Pages, size, title, author, protection
  text <file> [-o out.txt]         The text (to the terminal without -o)
  render <file> -o <folder|x.png>  Pages as pictures  [--dpi 150] [--format png|jpg]

Pages
  merge <a.pdf> <b.pdf>… -o out    One PDF from several files (PDFs, pictures, e-books…)  [--no-bookmarks]
  pages <file> --pages 3,1-2 -o out  Keep these pages in this order (drop page 2: --pages 1,3-)
  split <file> -o <folder>         One file per page  [--every N] [--parts \"1-3;4-9;10-\"]
  rotate <file> --angle 90 -o out  Turn pages: 90, 180, 270 or -90  [--pages]

Protection (PDFs)
  protect <file> -o out            AES-256  [--open-password P] [--owner-password P]
                                   [--deny print,copy,comment,pages,edit] (needs --owner-password)
  unlock <file> --password P -o out  Remove the protection (the permissions password)
  read-only <file> -o out          A copy that opens with no password and can't be changed
                                   (of a protected file: --password is the permissions password)

Other
  flatten <file> -o out            Form entries become part of the page  [--annotations: comments too]
  compress <file> -o out           Smaller PDF  [--level 0 lossless | 1 smaller (default) | 2 smallest]
  repair <file> -o out             Rewrite a damaged PDF
  convert <file> -o out.<ext>      To PDF from e-books, pictures, XPS, Office files; from any document to
                                   docx, xlsx, pptx, md, txt, png, jpg or tiff  [--dpi for pictures]

Options
  --pages 1-3,5,8-   Which pages (1 is the first; 8- is 8 to the end). Default: all. Every command that
                     reads one file takes it, except info and split
  --password P       The password that opens the file
  --json             One JSON object on standard output, for scripts and AI agents
  -o, --output       Where to write (an existing file there is replaced)
  --dpi N            36 to 1200 (render) or 36 to 600 (convert). Default: 150
  -h, --help         This help;  --version  Paginaut's version
An option a command doesn't use is an error (exit 2), never ignored.

Exit codes: 0 done, 1 failed, 2 wrong usage, 3 a password is needed or wrong.
";

/// Options that take a value (everything else starting with - is a switch).
const VALUED: &[&str] = &["-o", "--output", "--pages", "--password", "--dpi", "--format", "--angle", "--every", "--parts", "--level", "--open-password", "--owner-password", "--deny"];
const SWITCHES: &[&str] = &["--json", "--annotations", "--no-bookmarks", "-h", "--help", "--version"];
/// Taken by every command.
const COMMON: &[&str] = &["--json", "--password", "--help", "--version"];

/// The options each command uses (besides COMMON); None: not a command.
fn options_of(command: &str) -> Option<&'static [&'static str]> {
    Some(match command {
        "info" => &[],
        "text" => &["--pages", "--output"],
        "render" => &["--pages", "--output", "--dpi", "--format"],
        "merge" => &["--output", "--no-bookmarks"],
        "pages" => &["--pages", "--output"],
        "split" => &["--output", "--every", "--parts"],
        "rotate" => &["--pages", "--output", "--angle"],
        "protect" => &["--pages", "--output", "--open-password", "--owner-password", "--deny"],
        "unlock" | "read-only" | "repair" => &["--pages", "--output"],
        "flatten" => &["--pages", "--output", "--annotations"],
        "compress" => &["--pages", "--output", "--level"],
        "convert" => &["--pages", "--output", "--dpi"],
        _ => return None,
    })
}

// PDF permission bits, as the Protect dialog names them.
const PRINT: i32 = (1 << 2) | (1 << 11);
const COPY: i32 = 1 << 4;
const COMMENT: i32 = (1 << 5) | (1 << 8);
const PAGES: i32 = 1 << 10;
const EDIT: i32 = 1 << 3;

/// Whether this run is the command line (`--cli` first).
pub fn wanted() -> bool {
    std::env::args().nth(1).as_deref() == Some("--cli")
}

struct Fail {
    code: i32,
    kind: &'static str,
    msg: String,
}

fn usage(msg: impl Into<String>) -> Fail {
    Fail { code: 2, kind: "usage", msg: msg.into() }
}
fn failed(msg: impl Into<String>) -> Fail {
    Fail { code: 1, kind: "failed", msg: msg.into() }
}
impl From<String> for Fail {
    fn from(msg: String) -> Self {
        failed(msg)
    }
}

/// What a command did: the JSON answer, and what a person sees in the terminal.
struct Done {
    json: Value,
    text: String,
}

struct Args {
    command: String,
    files: Vec<String>,
    opts: HashMap<&'static str, String>,
    flags: Vec<&'static str>,
}

impl Args {
    fn parse(raw: Vec<String>) -> Result<Args, Fail> {
        let (mut files, mut opts, mut flags) = (Vec::new(), HashMap::new(), Vec::new());
        let mut it = raw.into_iter();
        while let Some(a) = it.next() {
            // --name=value as well as --name value.
            let (name, inline) = match a.split_once('=') {
                Some((n, v)) if n.starts_with("--") => (n.to_string(), Some(v.to_string())),
                _ => (a.clone(), None),
            };
            if let Some(&key) = VALUED.iter().find(|&&k| k == name) {
                let key = if key == "-o" { "--output" } else { key };
                let v = inline.or_else(|| it.next()).ok_or_else(|| usage(format!("{name} needs a value")))?;
                opts.insert(key, v);
            } else if let Some(&key) = SWITCHES.iter().find(|&&k| k == name) {
                flags.push(if key == "-h" { "--help" } else { key });
            } else if a.starts_with('-') && a.len() > 1 && !Path::new(&a).exists() {
                return Err(usage(format!("Unknown option {a}. See paginaut-cli --help")));
            } else {
                files.push(a);
            }
        }
        let command = if files.is_empty() { String::new() } else { files.remove(0) };
        // An AppImage's program doesn't start in the folder the person is in: their file names are read from there.
        if let Some(dir) = crate::app::started_in() {
            let from = |p: &str| dir.join(p).to_string_lossy().into_owned();
            files = files.iter().map(|f| from(f)).collect();
            if let Some(o) = opts.get_mut("--output").filter(|o| !o.trim().is_empty()) {
                *o = from(o);
            }
        }
        Ok(Args { command, files, opts, flags })
    }
    /// Refuses the command when an option given isn't one it uses (silently ignoring one would do the wrong thing).
    fn check_options(&self) -> Result<(), Fail> {
        let Some(own) = options_of(&self.command) else {
            return Err(usage(format!("Unknown command \"{}\". See paginaut-cli --help", self.command)));
        };
        let given = self.opts.keys().copied().chain(self.flags.iter().copied());
        for o in given {
            if !own.contains(&o) && !COMMON.contains(&o) {
                return Err(usage(format!("{} doesn't take {o}. See paginaut-cli --help", self.command)));
            }
        }
        // Given but empty (a script's variable with nothing in it): never taken as "all pages" or "no password".
        // (--password itself may be: the password of a file that has none.)
        for (o, v) in &self.opts {
            if v.trim().is_empty() && *o != "--password" {
                return Err(usage(format!("{o} is empty: give it a value, or leave it out")));
            }
        }
        Ok(())
    }
    fn has(&self, flag: &str) -> bool {
        self.flags.contains(&flag)
    }
    fn get(&self, key: &str) -> Option<&str> {
        self.opts.get(key).map(String::as_str)
    }
    fn file(&self) -> Result<&str, Fail> {
        match self.files.as_slice() {
            [f] => Ok(f),
            [] => Err(usage(format!("{} needs a file", self.command))),
            _ => Err(usage(format!("{} takes one file (got {})", self.command, self.files.len()))),
        }
    }
    fn output(&self) -> Result<String, Fail> {
        let o = self.get("--output").ok_or_else(|| usage(format!("{} needs -o <where to write>", self.command)))?;
        Ok(absolute(o))
    }
    fn number(&self, key: &str, default: f32) -> Result<f32, Fail> {
        match self.get(key) {
            None => Ok(default),
            Some(v) => v.parse().ok().filter(|n: &f32| n.is_finite()).ok_or_else(|| usage(format!("{key} needs a number (got {v})"))),
        }
    }
    /// `--dpi` for pictures: from 36 to what the command can make (the engine would quietly use the nearest).
    fn dpi(&self, max: f32) -> Result<f32, Fail> {
        let dpi = self.number("--dpi", 150.0)?;
        if !(36.0..=max).contains(&dpi) {
            return Err(usage(format!("--dpi must be between 36 and {max} for {}", self.command)));
        }
        Ok(dpi)
    }
}

fn absolute(p: &str) -> String {
    std::path::absolute(p).map(|p| p.to_string_lossy().into_owned()).unwrap_or_else(|_| p.to_string())
}

/// Page numbers (1-based, as people count) to document indices: "1-3,5,8-", "-4", "all".
fn page_list(spec: Option<&str>, count: usize) -> Result<Vec<usize>, Fail> {
    let spec = spec.unwrap_or("all").trim();
    if spec.eq_ignore_ascii_case("all") {
        return Ok((0..count).collect());
    }
    let bad = || usage(format!("--pages: can't read \"{spec}\" (like 1-3,5,8-; the file has {count} pages)"));
    let num = |s: &str| -> Result<usize, Fail> {
        let s = s.trim();
        if s.eq_ignore_ascii_case("last") {
            return Ok(count);
        }
        let n: usize = s.parse().map_err(|_| bad())?;
        if n == 0 || n > count {
            return Err(usage(format!("--pages: there's no page {n} (the file has {count} pages)")));
        }
        Ok(n)
    };
    let mut out = Vec::new();
    for part in spec.split(',') {
        let part = part.trim();
        if part.is_empty() {
            continue;
        }
        match part.split_once('-') {
            Some((a, b)) => {
                let a = if a.trim().is_empty() { 1 } else { num(a)? };
                let b = if b.trim().is_empty() { count } else { num(b)? };
                if a <= b {
                    out.extend(a - 1..b);
                } else {
                    out.extend((b - 1..a).rev());
                }
            }
            None => out.push(num(part)? - 1),
        }
    }
    if out.is_empty() {
        return Err(bad());
    }
    Ok(out)
}

fn open(engine: &Engine, path: &str, password: Option<&str>) -> Result<DocInfo, Fail> {
    if !Path::new(path).is_file() {
        return Err(failed(format!("There's no file {path}")));
    }
    let info = engine.open(&absolute(path)).map_err(|e| failed(format!("Couldn't open {path}: {e}")))?;
    if !info.needs_password {
        return Ok(info);
    }
    let Some(pw) = password else {
        return Err(Fail { code: 3, kind: "password", msg: format!("{path} needs a password to open: add --password <password>") });
    };
    engine.unlock(info.doc_id, pw)?.ok_or_else(|| Fail { code: 3, kind: "password", msg: format!("That isn't the password of {path}") })
}

/// The pages of the PDF just written at `out`, read from it: a damaged file can have lost some on the way.
fn pages_in(engine: &Engine, out: &str, password: Option<&str>) -> Option<usize> {
    engine.peek(out, password).ok().filter(|p| !p.locked).map(|p| p.pages)
}

/// What was saved at `out`: `pages` of the `asked` pages (fewer when some couldn't be read, which is said).
fn saved(out: &str, pages: usize, asked: usize) -> Done {
    let mut json = json!({ "output": out, "pages": pages, "bytes": size(out) });
    let mut text = format!("Saved {out} ({})", pages_word(pages));
    if let Some(lost) = asked.checked_sub(pages).filter(|&n| n > 0) {
        json["pagesLost"] = json!(lost);
        text = format!("{text}\nThe file is damaged: {} of {asked} couldn't be read and {} left out", pages_word(lost), if lost == 1 { "was" } else { "were" });
    }
    Done { json, text }
}

/// A save over the file itself that couldn't replace it: everything is in a copy beside it, and that's a failure.
fn not_replaced(out: &str, why: Option<&str>, kept: &str) -> Result<(), Fail> {
    match why {
        None => Ok(()),
        Some(_) => Err(failed(format!("{out} couldn't be replaced (another program may be using it), and is as it was. The new file is kept beside it: {kept}"))),
    }
}

fn pages_word(n: usize) -> String {
    format!("{n} page{}", if n == 1 { "" } else { "s" })
}

fn size(path: &str) -> u64 {
    std::fs::metadata(path).map(|m| m.len()).unwrap_or(0)
}

fn stem(path: &str) -> String {
    Path::new(path).file_stem().map(|s| s.to_string_lossy().into_owned()).unwrap_or_else(|| "page".into())
}

fn needs_owner() -> Fail {
    Fail { code: 3, kind: "password", msg: "Changing this file's protection needs its permissions (owner) password: --password <it>".into() }
}

/// Saves the open document's `order` pages, turned by `rot`, at `out`.
fn save(engine: &Engine, info: &DocInfo, order: Vec<usize>, rot: Vec<i32>, out: &str, opts: SaveOptions) -> Result<Done, Fail> {
    let special = opts.protect.is_some() || opts.compress.is_some() || opts.rewrite;
    if special && !info.is_pdf {
        // A drawn copy would come out unprotected, uncompressed: never report that as done.
        return Err(failed(format!("Only PDFs can be protected, unlocked, compressed or repaired: convert {} to a PDF first (paginaut-cli convert)", info.path)));
    }
    if opts.protect.is_some() && !engine.security(info.doc_id)?.owner {
        return Err(needs_owner());
    }
    let asked = order.len();
    if !info.is_pdf {
        // Other formats: the pages drawn into a new PDF.
        engine.save_parts(info.doc_id, vec![Part { pages: order, path: out.to_string() }], rot)?;
        return Ok(saved(out, pages_in(engine, out, None).unwrap_or(asked), asked));
    }
    let now = engine.save_with(info.doc_id, order, rot, Some(out.to_string()), opts)?;
    if now.not_saved.is_some() {
        not_replaced(out, now.not_saved.as_deref(), &engine.doc(info.doc_id)?.file())?;
    }
    Ok(saved(out, now.page_count, asked))
}

fn perms_json(perms: i32, protected: bool) -> Value {
    let on = |bit: i32| !protected || perms & bit == bit;
    json!({ "print": on(PRINT), "copy": on(COPY), "comment": on(COMMENT), "pages": on(PAGES), "edit": on(EDIT) })
}

/// The data folder the app keeps (Office conversions read its LibreOffice there).
fn local_data() -> PathBuf {
    const ID: &str = "app.paginaut.reader";
    #[cfg(windows)]
    if let Some(d) = std::env::var_os("LOCALAPPDATA") {
        return PathBuf::from(d).join(ID);
    }
    if let Some(d) = std::env::var_os("XDG_DATA_HOME").filter(|d| !d.is_empty()) {
        return PathBuf::from(d).join(ID);
    }
    std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".local/share").join(ID)).unwrap_or_else(|| std::env::temp_dir().join(ID))
}

/// The owner may change the file's protection: opened with the permissions password, or it has none, or `pw` is it.
fn as_owner(engine: &Engine, info: &DocInfo, pw: Option<&str>) -> Result<(), Fail> {
    if engine.security(info.doc_id)?.owner || pw.is_some_and(|p| engine.check_owner(info.doc_id, p).unwrap_or(false)) {
        Ok(())
    } else {
        Err(needs_owner())
    }
}

/// A file in the temp folder no other run (of the CLI or the app) is using.
fn temp_file(what: &str, ext: &str) -> Result<(PathBuf, std::fs::File), Fail> {
    let dir = std::env::temp_dir();
    for k in 0..100u32 {
        let nanos = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_nanos()).unwrap_or(0);
        let p = dir.join(format!("paginaut-cli-{what}-{}-{nanos}-{k}.{ext}", std::process::id()));
        match std::fs::OpenOptions::new().write(true).create_new(true).open(&p) {
            Ok(f) => return Ok((p, f)),
            Err(e) if e.kind() == std::io::ErrorKind::AlreadyExists => continue,
            Err(e) => return Err(failed(format!("Couldn't make a temporary file: {e}"))),
        }
    }
    Err(failed("Couldn't make a temporary file"))
}

fn run(engine: &Arc<Engine>, a: &Args) -> Result<Done, Fail> {
    a.check_options()?;
    let pw = a.get("--password");
    let all_rot = |n: usize| vec![0; n];
    match a.command.as_str() {
        "info" => {
            let info = open(engine, a.file()?, pw)?;
            let d = engine.doc(info.doc_id)?;
            let p = d.properties();
            let s = engine.security(info.doc_id)?;
            let protected = !s.method.is_empty();
            let labels = engine.page_labels(info.doc_id).unwrap_or(None);
            let json = json!({
                "file": info.path, "format": info.format, "isPdf": info.is_pdf, "pages": info.page_count, "bytes": info.file_size,
                "pageSize": info.first_size, "title": p.title, "author": p.author, "subject": p.subject, "keywords": p.keywords,
                "creator": p.creator, "producer": p.producer, "created": p.created, "modified": p.modified,
                "protection": if protected { Value::String(format!("{} {}-bit", s.method, s.bits)) } else { Value::Null },
                "opensWithPassword": s.opens, "allowed": perms_json(s.perms, protected), "pageLabels": labels,
            });
            let mm = |pt: f32| (pt / 72.0 * 25.4).round();
            let text = [
                format!("File:       {}", info.path),
                format!("Format:     {}", info.format),
                format!("Pages:      {}", info.page_count),
                format!("Page size:  {} x {} pt ({} x {} mm)", info.first_size[0].round(), info.first_size[1].round(), mm(info.first_size[0]), mm(info.first_size[1])),
                format!("File size:  {} bytes", info.file_size),
                format!("Title:      {}", p.title),
                format!("Author:     {}", p.author),
                format!("Protection: {}", if protected { format!("{} {}-bit{}", s.method, s.bits, if s.opens { ", needs a password to open" } else { "" }) } else { "none".into() }),
            ]
            .join("\n");
            Ok(Done { json, text })
        }
        "text" => {
            let info = open(engine, a.file()?, pw)?;
            let order = page_list(a.get("--pages"), info.page_count)?;
            let rot = all_rot(info.page_count);
            match a.get("--output") {
                Some(_) => {
                    let out = a.output()?;
                    engine.write_document(info.doc_id, &order, &rot, &out, "txt", "")?;
                    Ok(Done { json: json!({ "output": out, "pages": order.len(), "bytes": size(&out) }), text: format!("Saved {out}") })
                }
                None => {
                    // Made (empty) first, under a name of this run's own: parallel runs never share it.
                    let (tmp, file) = temp_file("text", "txt")?;
                    drop(file);
                    let tmp = tmp.to_string_lossy().into_owned();
                    let res = engine.write_document(info.doc_id, &order, &rot, &tmp, "txt", "");
                    let text = std::fs::read(&tmp).map(|b| String::from_utf8_lossy(&b).into_owned());
                    let _ = std::fs::remove_file(&tmp);
                    res?;
                    let text = text.map_err(|e| e.to_string())?;
                    Ok(Done { json: json!({ "pages": order.len(), "text": text }), text })
                }
            }
        }
        "render" => {
            let info = open(engine, a.file()?, pw)?;
            let order = page_list(a.get("--pages"), info.page_count)?;
            let dpi = a.dpi(1200.0)?;
            let out = a.output()?;
            let ext = Path::new(&out).extension().map(|e| e.to_string_lossy().to_ascii_lowercase());
            let picture = |e: &str| match e {
                "png" => Some("png"),
                "jpg" | "jpeg" => Some("jpg"),
                _ => None,
            };
            let given = match a.get("--format").map(|f| f.to_ascii_lowercase()) {
                Some(f) => Some(picture(&f).ok_or_else(|| usage(format!("--format is png or jpg (got {f})")))?),
                None => None,
            };
            // -o x.png: one page, to that file. Anything else is a folder for numbered files.
            let named = ext.as_deref().and_then(picture);
            if let Some(n) = named {
                if order.len() != 1 {
                    return Err(usage(format!("-o {out} names one picture, but {} are rendered: give a folder, or --pages with one page", pages_word(order.len()))));
                }
                if given.is_some_and(|g| g != n) {
                    return Err(usage(format!("--format {} doesn't match -o {out}", given.unwrap_or_default())));
                }
            }
            let format = given.or(named).unwrap_or("png");
            let single = named.is_some();
            if !single && Path::new(&out).is_file() {
                return Err(usage(format!("{out} is a file: give a folder for the pictures")));
            }
            let d = engine.doc(info.doc_id)?;
            let mut files = Vec::new();
            if !single {
                std::fs::create_dir_all(&out).map_err(|e| failed(format!("Couldn't make the folder {out}: {e}")))?;
            }
            let digits = info.page_count.to_string().len().max(3);
            for &i in &order {
                let bytes = d.page_image(i, 0, format, dpi)?;
                let name = format!("{}-{:0digits$}", stem(&info.path), i + 1);
                // A page asked for twice is two pictures.
                let path = (1..)
                    .map(|n| if single { out.clone() } else { Path::new(&out).join(if n == 1 { format!("{name}.{format}") } else { format!("{name} ({n}).{format}") }).to_string_lossy().into_owned() })
                    .find(|p| !files.contains(p))
                    .unwrap_or_default();
                crate::convert::replace_file(Path::new(&path), &bytes).map_err(|e| failed(format!("Couldn't write {path}: {e}")))?;
                files.push(path);
            }
            let text = files.join("\n");
            Ok(Done { json: json!({ "files": files, "dpi": dpi }), text })
        }
        "merge" => {
            if a.files.len() < 2 {
                return Err(usage("merge needs at least two files"));
            }
            for f in &a.files {
                if !Path::new(f).is_file() {
                    return Err(failed(format!("There's no file {f}")));
                }
            }
            let out = a.output()?;
            let sources = a.files.iter().map(|f| InsertSource { path: absolute(f), pages: None, password: pw.map(String::from) }).collect();
            let pages = engine.merge(sources, None, !a.has("--no-bookmarks"), &out).map_err(|e| {
                // The engine's way of asking for one (the app shows its password box).
                let locked = |msg: String| Fail { code: 3, kind: "password", msg };
                if let Some(f) = e.strip_prefix("PASSWORD:") {
                    locked(format!("{f} needs a password to open: add --password <password>"))
                } else if let Some(f) = e.strip_prefix("WRONG_PASSWORD:") {
                    locked(format!("That isn't the password of {f}"))
                } else {
                    failed(e)
                }
            })?;
            Ok(Done { json: json!({ "output": out, "pages": pages, "bytes": size(&out) }), text: format!("Saved {out} ({} from {} files)", pages_word(pages), a.files.len()) })
        }
        "pages" => {
            let info = open(engine, a.file()?, pw)?;
            if a.get("--pages").is_none() {
                return Err(usage("pages needs --pages (which pages to keep, in order)"));
            }
            let order = page_list(a.get("--pages"), info.page_count)?;
            save(engine, &info, order, all_rot(info.page_count), &a.output()?, SaveOptions::default())
        }
        "split" => {
            let info = open(engine, a.file()?, pw)?;
            let groups: Vec<Vec<usize>> = match (a.get("--parts"), a.get("--every")) {
                (Some(_), Some(_)) => return Err(usage("split takes --every or --parts, not both")),
                // (One ; at the end is only the end.)
                (Some(parts), None) => {
                    let parts = parts.trim_end();
                    parts.strip_suffix(';').unwrap_or(parts).split(';').map(|p| if p.trim().is_empty() { Err(usage("--parts: a file with no pages (like 1-3;4-9;10-)")) } else { page_list(Some(p), info.page_count) }).collect::<Result<_, _>>()?
                }
                (None, every) => {
                    let n: usize = every.unwrap_or("1").parse().ok().filter(|&n| n > 0).ok_or_else(|| usage("--every needs a number of pages"))?;
                    (0..info.page_count).collect::<Vec<_>>().chunks(n).map(<[usize]>::to_vec).collect()
                }
            };
            let dir = a.output()?;
            std::fs::create_dir_all(&dir).map_err(|e| failed(format!("Couldn't make the folder {dir}: {e}")))?;
            let digits = groups.len().to_string().len().max(2);
            let s = stem(&info.path);
            let parts: Vec<Part> = groups
                .into_iter()
                .enumerate()
                .map(|(k, pages)| Part { pages, path: Path::new(&dir).join(format!("{s}-{:0digits$}.pdf", k + 1)).to_string_lossy().into_owned() })
                .collect();
            let files: Vec<String> = parts.iter().map(|p| p.path.clone()).collect();
            engine.save_parts(info.doc_id, parts, all_rot(info.page_count))?;
            let text = files.join("\n");
            Ok(Done { json: json!({ "files": files }), text })
        }
        "rotate" => {
            let info = open(engine, a.file()?, pw)?;
            let angle: i32 = a.get("--angle").ok_or_else(|| usage("rotate needs --angle 90, 180, 270 or -90"))?.parse().map_err(|_| usage("--angle needs a number"))?;
            if angle % 90 != 0 {
                return Err(usage("--angle must be a multiple of 90"));
            }
            let mut rot = all_rot(info.page_count);
            for i in page_list(a.get("--pages"), info.page_count)? {
                rot[i] = angle.rem_euclid(360);
            }
            save(engine, &info, (0..info.page_count).collect(), rot, &a.output()?, SaveOptions::default())
        }
        "protect" => {
            let info = open(engine, a.file()?, pw)?;
            let user = a.get("--open-password").unwrap_or("").to_string();
            let owner = a.get("--owner-password").unwrap_or("").to_string();
            let mut perms = -1;
            if let Some(deny) = a.get("--deny") {
                for d in deny.split(',').map(str::trim).filter(|d| !d.is_empty()) {
                    perms &= !match d {
                        "print" => PRINT,
                        "copy" => COPY,
                        "comment" | "comments" | "forms" => COMMENT,
                        "pages" => PAGES,
                        "edit" | "modify" => EDIT,
                        _ => return Err(usage(format!("--deny: unknown right \"{d}\" (print, copy, comment, pages, edit)"))),
                    };
                }
            }
            if user.is_empty() && perms == -1 {
                return Err(usage("protect needs --open-password, or --deny with --owner-password"));
            }
            if perms != -1 && owner.is_empty() {
                return Err(usage("--deny needs --owner-password, or anyone could lift the restrictions (for a copy nobody can change, use read-only)"));
            }
            if perms != -1 && owner == user {
                return Err(usage("Use a different --owner-password than --open-password, or anyone who can open the file could lift the restrictions"));
            }
            let owner = if owner.is_empty() { user.clone() } else { owner };
            let order = page_list(a.get("--pages"), info.page_count)?;
            if info.is_pdf {
                as_owner(engine, &info, pw)?;
            }
            let opts = SaveOptions { protect: Some(Protection { remove: false, user, owner, perms }), ..Default::default() };
            let mut done = save(engine, &info, order, all_rot(info.page_count), &a.output()?, opts)?;
            done.text = done.text.replace("Saved", "Protected");
            Ok(done)
        }
        "unlock" => {
            let path = a.file()?;
            let info = open(engine, path, pw)?;
            if !info.is_pdf || engine.security(info.doc_id)?.method.is_empty() {
                return Err(failed(format!("{path} isn't protected")));
            }
            as_owner(engine, &info, pw)?;
            let order = page_list(a.get("--pages"), info.page_count)?;
            let opts = SaveOptions { protect: Some(Protection { remove: true, user: String::new(), owner: String::new(), perms: -1 }), ..Default::default() };
            save(engine, &info, order, all_rot(info.page_count), &a.output()?, opts)
        }
        "read-only" | "flatten" => {
            let info = open(engine, a.file()?, pw)?;
            if !info.is_pdf {
                return Err(failed("Only PDFs can be flattened or made read-only: convert it to a PDF first"));
            }
            let read_only = a.command == "read-only";
            if read_only {
                // It's protected anew: like protect, only the owner of a protected file may.
                as_owner(engine, &info, pw)?;
            }
            let order = page_list(a.get("--pages"), info.page_count)?;
            let pages = order.len();
            let out = a.output()?;
            engine.save_flattened(info.doc_id, out.clone(), order, all_rot(info.page_count), read_only || a.has("--annotations"), read_only)?;
            let mut done = saved(&out, pages_in(engine, &out, pw).unwrap_or(pages), pages);
            if read_only {
                done.text = format!("{}\nIt opens without a password and can be read, printed and copied from, but not changed", done.text);
            }
            Ok(done)
        }
        "compress" | "repair" => {
            let info = open(engine, a.file()?, pw)?;
            let opts = if a.command == "repair" {
                SaveOptions { rewrite: true, ..Default::default() }
            } else {
                let level = match a.get("--level").unwrap_or("1") {
                    "0" => 0,
                    "1" => 1,
                    "2" => 2,
                    l => return Err(usage(format!("--level is 0, 1 or 2 (got {l})"))),
                };
                SaveOptions { compress: Some(level), ..Default::default() }
            };
            let before = info.file_size;
            let order = page_list(a.get("--pages"), info.page_count)?;
            let mut done = save(engine, &info, order, all_rot(info.page_count), &a.output()?, opts)?;
            let after = done.json["bytes"].as_u64().unwrap_or(0);
            done.json["bytesBefore"] = json!(before);
            if a.command == "compress" {
                done.text = format!("{} ({} KB to {} KB)", done.text, before / 1024, after / 1024);
            }
            Ok(done)
        }
        "convert" => {
            let path = a.file()?;
            let out = a.output()?;
            let ext = Path::new(&out).extension().map(|e| e.to_string_lossy().to_ascii_lowercase()).unwrap_or_default();
            let format = match ext.as_str() {
                "jpeg" => "jpg",
                "tif" => "tiff",
                "pdf" | "docx" | "xlsx" | "pptx" | "md" | "txt" | "png" | "jpg" | "tiff" => ext.as_str(),
                _ => return Err(usage(format!("convert writes pdf, docx, xlsx, pptx, md, txt, png, jpg or tiff (not \"{ext}\")"))),
            };
            let pictures = matches!(format, "png" | "jpg" | "tiff");
            if a.get("--dpi").is_some() && !pictures {
                return Err(usage("--dpi is for pictures (png, jpg, tiff)"));
            }
            // Office files open through a PDF made by Microsoft Office or LibreOffice, as in the app. Shared: the
            // app's cache isn't cleared from here.
            let office = Arc::new(crate::office::Office::shared(&local_data()));
            let o = office.clone();
            engine.set_converter(Arc::new(move |p: &str, e: Option<&str>| o.convert(p, e)));
            // Opened like any other file: --password and --pages work here too.
            let info = open(engine, path, pw)?;
            let order = page_list(a.get("--pages"), info.page_count)?;
            if format == "pdf" {
                let pages = order.len();
                engine.save_parts(info.doc_id, vec![Part { pages: order, path: out.clone() }], all_rot(info.page_count))?;
                let mut done = saved(&out, pages_in(engine, &out, pw).unwrap_or(pages), pages);
                done.json["files"] = json!([out]);
                return Ok(done);
            }
            let r = crate::convert::Request {
                doc: info.doc_id,
                shown: order.clone(),
                order,
                rot: all_rot(info.page_count),
                format: format.into(),
                out: out.clone(),
                engine: None,
                // Not given: the app's own default.
                dpi: if a.get("--dpi").is_some() { Some(a.dpi(600.0)?) } else { None },
            };
            let cancel = std::sync::atomic::AtomicBool::new(false);
            let done = crate::convert::run(engine, &office, &r, &cancel, &mut |_, _| {})?;
            let mut text = done.files.join("\n");
            if !done.note.is_empty() {
                text = format!("{text}\n{}", done.note);
            }
            Ok(Done { json: json!({ "files": done.files, "by": done.by, "note": done.note }), text })
        }
        "" => Err(usage("No command. See paginaut-cli --help")),
        other => Err(usage(format!("Unknown command \"{other}\". See paginaut-cli --help"))),
    }
}

/// Runs the command line and returns the exit code.
/// Writes a line to standard output (`err`: standard error). A reader that stopped reading (`| head`) isn't a
/// failure: println! would panic there, and the app's release build aborts on a panic.
fn say(err: bool, text: &str) {
    use std::io::Write;
    let res = if err { writeln!(std::io::stderr().lock(), "{text}") } else { writeln!(std::io::stdout().lock(), "{text}") };
    let _ = res;
}

pub fn main() -> i32 {
    // Linux: temporary copies of documents in the user's own folder, not the shared /tmp (as the app does).
    #[cfg(target_os = "linux")]
    crate::private_temp();
    #[cfg(windows)]
    attach_console();
    let raw: Vec<String> = std::env::args().skip(2).collect();
    let json_out = raw.iter().any(|a| a == "--json");
    let report = |f: Fail| {
        if json_out {
            say(false, &json!({ "ok": false, "error": f.kind, "message": f.msg }).to_string());
        } else {
            say(true, &format!("paginaut-cli: {}", f.msg));
        }
        f.code
    };
    let args = match Args::parse(raw) {
        Ok(a) => a,
        Err(f) => return report(f),
    };
    if args.has("--version") || args.command == "version" {
        let v = env!("CARGO_PKG_VERSION");
        say(false, &if json_out { json!({ "ok": true, "version": v }).to_string() } else { format!("Paginaut {v}") });
        return 0;
    }
    if args.has("--help") || args.command == "help" {
        say(false, &if json_out { json!({ "ok": true, "help": USAGE }).to_string() } else { USAGE.trim_end().to_string() });
        return 0;
    }
    if args.command.is_empty() {
        // No command: the help goes to standard error (standard output stays empty, or one JSON object).
        if json_out {
            return report(usage("No command. See paginaut-cli --help"));
        }
        say(true, USAGE.trim_end());
        return 2;
    }
    let engine = match Engine::new(2, 256 << 20) {
        Ok(e) => e,
        Err(e) => return report(failed(format!("The PDF engine didn't start: {e}"))),
    };
    match run(&engine, &args) {
        Ok(done) => {
            if json_out {
                let mut v = json!({ "ok": true, "command": args.command });
                if let (Some(o), Value::Object(d)) = (v.as_object_mut(), done.json) {
                    o.extend(d);
                }
                say(false, &v.to_string());
            } else if !done.text.is_empty() {
                say(false, &done.text);
            }
            0
        }
        Err(f) => report(f),
    }
}

/// Windows: the app is a window program, so started from a terminal directly (not through paginaut-cli.exe, which
/// hands it its own output) it has nowhere to print; it borrows the terminal's.
#[cfg(windows)]
fn attach_console() {
    use windows::Win32::System::Console::{AttachConsole, GetStdHandle, ATTACH_PARENT_PROCESS, STD_OUTPUT_HANDLE};
    let has = unsafe { GetStdHandle(STD_OUTPUT_HANDLE) }.is_ok_and(|h| !h.is_invalid() && !h.0.is_null());
    if !has {
        let _ = unsafe { AttachConsole(ATTACH_PARENT_PROCESS) };
    }
}

/// Windows installer: puts the install folder on the user's PATH (`add`) or takes it off (`remove`), so
/// paginaut-cli runs in any new terminal.
#[cfg(windows)]
pub fn set_path(add: bool, dir: &Path) -> Result<(), String> {
    use windows::core::{HSTRING, PCWSTR};
    use windows::Win32::Foundation::{LPARAM, WPARAM};
    use windows::Win32::System::Environment::ExpandEnvironmentStringsW;
    use windows::Win32::System::Registry::{RegCloseKey, RegDeleteValueW, RegOpenKeyExW, RegQueryValueExW, RegSetValueExW, HKEY, HKEY_CURRENT_USER, KEY_READ, KEY_WRITE, REG_EXPAND_SZ, REG_VALUE_TYPE};
    use windows::Win32::UI::WindowsAndMessaging::{SendMessageTimeoutW, HWND_BROADCAST, SMTO_ABORTIFHUNG, WM_SETTINGCHANGE};
    let mut key = HKEY::default();
    unsafe { RegOpenKeyExW(HKEY_CURRENT_USER, &HSTRING::from("Environment"), None, KEY_READ | KEY_WRITE, &mut key) }.ok().map_err(|e| e.to_string())?;
    let name = HSTRING::from("Path");
    let read = || -> (String, REG_VALUE_TYPE) {
        let (mut len, mut kind) = (0u32, REG_VALUE_TYPE::default());
        if unsafe { RegQueryValueExW(key, &name, None, Some(&mut kind), None, Some(&mut len)) }.is_err() || len == 0 {
            return (String::new(), REG_EXPAND_SZ);
        }
        let mut buf = vec![0u16; len as usize / 2 + 1];
        let _ = unsafe { RegQueryValueExW(key, &name, None, Some(&mut kind), Some(buf.as_mut_ptr().cast()), Some(&mut len)) };
        buf.truncate(len as usize / 2);
        while buf.last() == Some(&0) {
            buf.pop();
        }
        (String::from_utf16_lossy(&buf), kind)
    };
    let (cur, kind) = read();
    // Entries written with variables (%LOCALAPPDATA%\Paginaut) count as the folder too.
    let expand = |e: &str| -> String {
        let src = HSTRING::from(e);
        let mut buf = vec![0u16; 32768];
        let n = unsafe { ExpandEnvironmentStringsW(&src, Some(&mut buf)) } as usize;
        if n == 0 || n > buf.len() {
            return e.to_string();
        }
        String::from_utf16_lossy(&buf[..n - 1])
    };
    let dir_s = dir.to_string_lossy().trim_end_matches('\\').to_string();
    let same = |e: &str| expand(e.trim()).trim_end_matches('\\').eq_ignore_ascii_case(&dir_s);
    let mut entries: Vec<&str> = cur.split(';').filter(|e| !e.trim().is_empty()).collect();
    let had = entries.iter().any(|e| same(e));
    let res = if add == had {
        Ok(())
    } else {
        if add {
            entries.push(&dir_s);
        } else {
            entries.retain(|e| !same(e));
        }
        if entries.is_empty() {
            // Nothing else on the user's PATH: no value rather than an empty one.
            unsafe { RegDeleteValueW(key, &name) }.ok().map_err(|e| e.to_string())
        } else {
            let new: Vec<u16> = entries.join(";").encode_utf16().chain(std::iter::once(0)).collect();
            let bytes = unsafe { std::slice::from_raw_parts(new.as_ptr().cast::<u8>(), new.len() * 2) };
            let kind = if kind == REG_EXPAND_SZ || kind.0 == 1 { kind } else { REG_EXPAND_SZ };
            unsafe { RegSetValueExW(key, &name, None, kind, Some(bytes)) }.ok().map_err(|e| e.to_string())
        }
    };
    let _ = unsafe { RegCloseKey(key) };
    if res.is_ok() && add != had {
        // Tell Explorer (and terminals it starts) that the environment changed.
        let env = HSTRING::from("Environment");
        unsafe { SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, WPARAM(0), LPARAM(PCWSTR(env.as_ptr()).0 as isize), SMTO_ABORTIFHUNG, 3000, None) };
    }
    res
}

#[cfg(test)]
mod tests {
    use super::{not_replaced, page_list, saved};

    /// The file couldn't be replaced: a failure that says where the new one is.
    #[test]
    fn a_kept_copy_is_a_failure() {
        assert!(not_replaced("a.pdf", None, "").is_ok());
        let f = not_replaced("a.pdf", Some("in use"), "a.pdf.paginaut-tmp").err().unwrap();
        assert_eq!((f.code, f.kind), (1, "failed"));
        assert!(f.msg.contains("a.pdf.paginaut-tmp"), "{}", f.msg);
    }

    #[test]
    fn lost_pages_are_said() {
        let d = saved("nowhere.pdf", 756, 1000);
        assert_eq!((d.json["pages"].as_u64(), d.json["pagesLost"].as_u64()), (Some(756), Some(244)));
        assert!(d.text.contains("244 pages of 1000 couldn't be read"), "{}", d.text);
        assert!(saved("nowhere.pdf", 3, 3).json.get("pagesLost").is_none());
    }

    #[test]
    fn pages() {
        let p = |s: &str| page_list(Some(s), 10).ok();
        assert_eq!(p("all"), Some((0..10).collect()));
        assert_eq!(p("1-3,5"), Some(vec![0, 1, 2, 4]));
        assert_eq!(p("8-"), Some(vec![7, 8, 9]));
        assert_eq!(p("-2"), Some(vec![0, 1]));
        assert_eq!(p("3-1"), Some(vec![2, 1, 0]));
        assert_eq!(p("last"), Some(vec![9]));
        assert_eq!(p("11"), None);
        assert_eq!(p("x"), None);
        assert_eq!((p(""), p(" , ")), (None, None));
        assert_eq!(page_list(None, 3).ok(), Some(vec![0, 1, 2]));
    }
}
