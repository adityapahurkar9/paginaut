//! The Convert menu's "From PDF" side: the document's pages as Word, Excel, PowerPoint, pictures or text.
//! Microsoft Office and LibreOffice do what they do best when they're here (Word reads PDFs into editable
//! documents; LibreOffice turns pages into editable slides); Paginaut's own writers cover the rest.

use crate::engine::{can_stand_in, free_path, take_place, DocId, Engine, Part};
use crate::office::Office;
use serde::{Deserialize, Serialize};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::Duration;

const TIMEOUT: Duration = Duration::from_secs(300);

#[derive(Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct Request {
    pub doc: DocId,
    /// Pages to convert (document page indices, in this order) and every page's turn.
    pub order: Vec<usize>,
    /// Where each of those pages is shown (0-based place among the pages as they are now, moved and deleted ones
    /// counted): what numbered files and sheets are named by. Without it, the place in `order`.
    #[serde(default)]
    pub shown: Vec<usize>,
    pub rot: Vec<i32>,
    /// "docx", "xlsx", "pptx", "md", "png", "jpg", "tiff" or "txt".
    pub format: String,
    /// The file to write (for PNG/JPG with several pages: numbered files named after it).
    pub out: String,
    /// "msoffice", "libreoffice" or "builtin"; the best one here when absent.
    pub engine: Option<String>,
    /// Pictures only.
    pub dpi: Option<f32>,
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
pub struct Done {
    pub files: Vec<String>,
    /// Who made them ("Microsoft Word", "LibreOffice", "Paginaut").
    pub by: String,
    /// Anything worth knowing about the result.
    pub note: String,
}

/// What each target can be made with here, best first (for the dialog).
#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
pub struct Options {
    pub docx: Vec<String>,
    pub pptx: Vec<String>,
}

pub fn options(office: &Office) -> Options {
    let e = office.engines();
    let ms = e.msoffice.as_ref();
    let lo = e.pack.is_some() || e.installed.is_some();
    let mut docx = Vec::new();
    if ms.is_some_and(|m| m.word) {
        docx.push("msoffice".into());
    }
    docx.push("builtin".into());
    let mut pptx = Vec::new();
    if lo {
        pptx.push("libreoffice".into());
    }
    if ms.is_some_and(|m| m.powerpoint) {
        pptx.push("msoffice".into());
    }
    Options { docx, pptx }
}

fn stem_of(out: &Path) -> String {
    out.file_stem().map(|s| s.to_string_lossy().into_owned()).unwrap_or_else(|| "page".into())
}

/// A PDF of the pages as they are now (unsaved changes included) for Word or LibreOffice to read.
fn temp_pdf(engine: &Engine, r: &Request) -> Result<PathBuf, String> {
    let dir = std::env::temp_dir().join("Paginaut").join("convert");
    std::fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
    let tmp = free_path(&dir.to_string_lossy(), "pages", "pdf");
    engine.save_parts(r.doc, vec![Part { pages: r.order.clone(), path: tmp.to_string_lossy().into_owned() }], r.rot.clone())?;
    Ok(tmp)
}

/// Puts `data` at `path`, over a file that's there, which a failure leaves as it was: it's written whole under a name of
/// its own first and then takes the file's place. Where that can't be done (no new files allowed in the folder, a name
/// too long to add to, a file another program holds), it's written into the file itself.
pub(crate) fn replace_file(path: &Path, data: &[u8]) -> std::io::Result<()> {
    if path.symlink_metadata().is_err() {
        // Nothing there: half a picture isn't left behind either.
        return std::fs::write(path, data).inspect_err(|_| drop(std::fs::remove_file(path)));
    }
    // A link stays one: what it points at is replaced. (One that points at nothing is written through.)
    let Ok(path) = &path.canonicalize() else { return std::fs::write(path, data) };
    // A file that mayn't be written is refused, also where the folder would let it be replaced (Linux).
    let old = std::fs::OpenOptions::new().write(true).open(path)?.metadata()?;
    // A short name: the file's own can be as long as names get.
    let dir = path.parent().map(|p| p.to_string_lossy().into_owned()).unwrap_or_default();
    let tmp = free_path(&dir, &format!("paginaut-{}", std::process::id()), "tmp");
    let mut make = std::fs::OpenOptions::new();
    make.write(true).create_new(true);
    // Until it's in place it has the folder's permissions, which can let more people read it than the file's own do.
    #[cfg(windows)]
    std::os::windows::fs::OpenOptionsExt::share_mode(&mut make, 0);
    let Ok(mut new) = make.open(&tmp) else { return overwrite(path, data) };
    let stands_in = new.metadata().is_ok_and(|m| can_stand_in(&m, &old)) && std::fs::set_permissions(&tmp, old.permissions()).is_ok();
    // Failing here (a full disk), the file there hasn't been touched: it isn't tried on that one next.
    let res = std::io::Write::write_all(&mut new, data).and_then(|_| flushed(new.sync_all()));
    drop(new);
    let res = res.and_then(|_| if stands_in && take_place(&tmp, path) { Ok(()) } else { overwrite(path, data) });
    let _ = std::fs::remove_file(&tmp);
    res
}

/// What came of flushing a file to its drive. Some network and virtual drives can't: what was written is there all the
/// same, and only the drive's own errors count.
fn flushed(res: std::io::Result<()>) -> std::io::Result<()> {
    match res {
        Err(e) if matches!(e.kind(), std::io::ErrorKind::Unsupported | std::io::ErrorKind::InvalidInput) => Ok(()),
        // "Incorrect function", "The request is not supported".
        #[cfg(windows)]
        Err(e) if matches!(e.raw_os_error(), Some(1 | 50)) => Ok(()),
        res => res,
    }
}

/// Writes `data` into the file at `path`, and puts back what was in it if that fails partway.
fn overwrite(path: &Path, data: &[u8]) -> std::io::Result<()> {
    let old = std::fs::read(path)?;
    let Err(e) = std::fs::write(path, data) else { return Ok(()) };
    if std::fs::read(path).is_ok_and(|now| now == old) || std::fs::write(path, &old).is_ok() {
        return Err(e);
    }
    // Not even that (the drive is gone): kept where it can be found.
    let name = path.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
    let kept = free_path(&std::env::temp_dir().to_string_lossy(), "Paginaut, the picture that was there", &name);
    std::fs::write(&kept, &old)?;
    Err(std::io::Error::new(e.kind(), format!("{e}. The picture that was there is kept as {}", kept.display())))
}

pub fn run(engine: &Engine, office: &Office, r: &Request, cancel: &AtomicBool, progress: &mut dyn FnMut(usize, usize)) -> Result<Done, String> {
    if r.order.is_empty() {
        return Err("No pages to convert.".into());
    }
    let out = PathBuf::from(&r.out);
    let dir = out.parent().map(|p| p.to_string_lossy().into_owned()).unwrap_or_default();
    let rot = |page: usize| r.rot.get(page).copied().unwrap_or(0);
    let stopped = || cancel.load(Ordering::Acquire);
    // A page's number as the user sees it (not its place in the file, which moving and deleting pages change).
    let number = |k: usize| r.shown.get(k).copied().unwrap_or(k) + 1;
    let opts = options(office);
    let pick = |list: &[String]| -> Option<String> {
        match &r.engine {
            Some(e) if list.contains(e) => Some(e.clone()),
            Some(_) => None,
            None => list.first().cloned(),
        }
    };
    let done = |by: &str, note: String| Ok(Done { files: vec![r.out.clone()], by: by.into(), note });
    match r.format.as_str() {
        "txt" => {
            engine.write_document(r.doc, &r.order, &r.rot, &r.out, "txt", "")?;
            let len = std::fs::metadata(&out).map(|m| m.len()).unwrap_or(0);
            done("Paginaut", if len < 8 { "The pages have no text (scans need Tools › OCR first).".into() } else { String::new() })
        }
        "docx" => match pick(&opts.docx).ok_or("That program isn't available.")?.as_str() {
            "msoffice" => {
                progress(0, 1);
                let tmp = temp_pdf(engine, r)?;
                let res = crate::office::com::pdf_to_word(&tmp.to_string_lossy(), &r.out, TIMEOUT);
                let _ = std::fs::remove_file(&tmp);
                res.map_err(|e| format!("Microsoft Word couldn't convert the pages: {e}"))?;
                done("Microsoft Word", String::new())
            }
            _ => {
                let d = engine.doc(r.doc)?;
                crate::docx::write(&d, &r.order, &r.out, &mut |k, n| {
                    progress(k, n);
                    !stopped()
                })?;
                done("Paginaut", "The text, tables and pictures in reading order; the page layout isn't kept. Microsoft Word keeps more of it.".into())
            }
        },
        "md" => {
            let d = engine.doc(r.doc)?;
            let n = crate::markdown::write(&d, &r.order, &r.out, &mut |k, n| {
                progress(k, n);
                !stopped()
            })?;
            let stem = stem_of(&out);
            done("Paginaut", if n > 0 { format!("{n} {} saved in \"{stem}_files\" next to it.", if n == 1 { "picture" } else { "pictures" }) } else { String::new() })
        }
        "xlsx" => {
            let d = engine.doc(r.doc)?;
            let mut found = Vec::new();
            for (k, &page) in r.order.iter().enumerate() {
                if stopped() {
                    return Err("stopped".into());
                }
                progress(k, r.order.len());
                for (i, t) in d.tables(page)?.into_iter().enumerate() {
                    let name = if i == 0 { format!("Page {}", number(k)) } else { format!("Page {} ({})", number(k), i + 1) };
                    found.push((name, t));
                }
            }
            if found.is_empty() {
                return Err("No tables were found on these pages. (Scanned pages need Tools › OCR first.)".into());
            }
            let refs: Vec<(String, &crate::engine::table::Table)> = found.iter().map(|(n, t)| (n.clone(), t)).collect();
            replace_file(&out, &crate::engine::table::workbook(&refs)).map_err(|e| format!("Couldn't write {}: {e}", r.out))?;
            let n = found.len();
            done("Paginaut", format!("{n} {} found, a sheet each.", if n == 1 { "table" } else { "tables" }))
        }
        "pptx" => match pick(&opts.pptx).ok_or("Making PowerPoint files needs LibreOffice (free, in Convert › Office suite choices) or Microsoft PowerPoint.")?.as_str() {
            "libreoffice" => {
                progress(0, 1);
                let tmp = temp_pdf(engine, r)?;
                let res = office.pdf_to_slides(&tmp.to_string_lossy(), &out);
                let _ = std::fs::remove_file(&tmp);
                res?;
                done("LibreOffice", String::new())
            }
            _ => {
                // PowerPoint doesn't read PDFs: a slide per page, as a picture.
                let dir = std::env::temp_dir().join("Paginaut").join("convert");
                std::fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
                let mut pictures = Vec::new();
                let d = engine.doc(r.doc)?;
                let res = (|| -> Result<(), String> {
                    for (k, &page) in r.order.iter().enumerate() {
                        if stopped() {
                            return Err("stopped".into());
                        }
                        progress(k, r.order.len());
                        let b = d.bounds(page)?;
                        let (w, h) = if rot(page) % 180 == 0 { (b[2] - b[0], b[3] - b[1]) } else { (b[3] - b[1], b[2] - b[0]) };
                        let file = free_path(&dir.to_string_lossy(), &format!("slide-{}", k + 1), "png");
                        std::fs::write(&file, d.page_image(page, rot(page), "png", 150.0)?).map_err(|e| e.to_string())?;
                        pictures.push((file.to_string_lossy().into_owned(), w, h));
                    }
                    crate::office::com::picture_slides(pictures.clone(), &r.out, TIMEOUT)
                })();
                for (f, _, _) in &pictures {
                    let _ = std::fs::remove_file(f);
                }
                res?;
                done("Microsoft PowerPoint", "Each page is a picture on its slide. For editable slides, get LibreOffice (Convert › Office suite choices).".into())
            }
        },
        "png" | "jpg" | "tiff" => {
            let dpi = r.dpi.unwrap_or(150.0).clamp(36.0, 600.0);
            let d = engine.doc(r.doc)?;
            if r.format == "tiff" {
                // Written beside the chosen name and put there when whole: stopped or failed partway, nothing is
                // left, and a file that was there is still there.
                crate::engine::write_beside(&r.out, |part| {
                    let mut tiff = crate::tiff::Tiff::create(Path::new(part))?;
                    for (k, &page) in r.order.iter().enumerate() {
                        if stopped() {
                            return Err("stopped".into());
                        }
                        progress(k, r.order.len());
                        tiff.add_pnm(&d.page_image(page, rot(page), "pnm", dpi)?, dpi)?;
                    }
                    tiff.finish().map(drop)
                })?;
                return done("Paginaut", String::new());
            }
            let stem = stem_of(&out);
            let mut files: Vec<PathBuf> = Vec::new();
            let res = (|| -> Result<(), String> {
                for (k, &page) in r.order.iter().enumerate() {
                    if stopped() {
                        return Err("stopped".into());
                    }
                    progress(k, r.order.len());
                    let image = d.page_image(page, rot(page), &r.format, dpi)?;
                    // One page: the name chosen. Several: numbered after it as the pages are shown ("report-1.png"),
                    // next to it.
                    if r.order.len() == 1 {
                        replace_file(&out, &image).map_err(|e| format!("Couldn't write {}: {e}", out.display()))?;
                        files.push(out.clone());
                        continue;
                    }
                    let file = free_path(&dir, &format!("{stem}-{}", number(k)), &r.format);
                    files.push(file.clone());
                    std::fs::write(&file, image).map_err(|e| format!("Couldn't write {}: {e}", file.display()))?;
                }
                Ok(())
            })();
            if let Err(e) = res {
                // Stopped or failed partway: the pictures written so far go (each has a name nothing had before; a
                // single page's, which can be a file that was there, is only listed once it's written).
                for f in &files {
                    let _ = std::fs::remove_file(f);
                }
                return Err(e);
            }
            Ok(Done { files: files.iter().map(|f| f.to_string_lossy().into_owned()).collect(), by: "Paginaut".into(), note: String::new() })
        }
        f => Err(format!("unknown format {f}")),
    }
}

#[cfg(test)]
mod tests {
    /// A picture that can't be written over the one there leaves that one alone (it used to be deleted).
    #[test]
    fn failed_replace_keeps_the_file() {
        let dir = std::env::temp_dir().join(format!("paginaut-replace-test-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let file = dir.join("page.png");
        std::fs::write(&file, b"old").unwrap();
        super::replace_file(&file, b"new").unwrap();
        assert_eq!(std::fs::read(&file).unwrap(), b"new");
        // A folder of that name can't be replaced on any system; what's in it stays.
        let folder = dir.join("folder.png");
        std::fs::create_dir_all(&folder).unwrap();
        std::fs::write(folder.join("kept"), b"kept").unwrap();
        assert!(super::replace_file(&folder, b"new").is_err());
        assert_eq!(std::fs::read(folder.join("kept")).unwrap(), b"kept");
        // Its own permissions stay: here, only the one who runs this may read it, whatever the folder's say.
        #[cfg(windows)]
        {
            let icacls = |args: &[&str]| {
                let o = std::process::Command::new("icacls").arg(&file).args(args).output().unwrap();
                assert!(o.status.success(), "icacls: {}", String::from_utf8_lossy(&o.stdout));
                String::from_utf8_lossy(&o.stdout).into_owned()
            };
            let me = std::env::var("USERNAME").unwrap();
            icacls(&["/inheritance:r", "/grant:r", &format!("{me}:F")]);
            let before = icacls(&[]);
            super::replace_file(&file, b"new").unwrap();
            assert_eq!(std::fs::read(&file).unwrap(), b"new");
            assert_eq!(icacls(&[]), before, "the file's own permissions");
            icacls(&["/reset"]);
        }
        #[cfg(windows)]
        {
            let set = |on: bool| {
                let mut p = std::fs::metadata(&file).unwrap().permissions();
                p.set_readonly(on);
                std::fs::set_permissions(&file, p).unwrap();
            };
            set(true);
            assert!(super::replace_file(&file, b"newer").is_err());
            assert_eq!(std::fs::read(&file).unwrap(), b"new");
            set(false);
        }
        assert_eq!(std::fs::read_dir(&dir).unwrap().count(), 2, "no temporary file left");
        // A name as long as they get: nothing can be added to it.
        let long = dir.join(format!("{}.png", "n".repeat(if cfg!(windows) { 120 } else { 251 })));
        std::fs::write(&long, b"old").unwrap();
        super::replace_file(&long, b"new").unwrap();
        assert_eq!(std::fs::read(&long).unwrap(), b"new");
        super::overwrite(&long, b"newer").unwrap();
        assert_eq!(std::fs::read(&long).unwrap(), b"newer");
        #[cfg(unix)]
        {
            use std::os::unix::fs::{symlink, PermissionsExt};
            let mode = |p: &std::path::Path, m: u32| std::fs::set_permissions(p, std::fs::Permissions::from_mode(m)).unwrap();
            // The file's own permissions stay.
            mode(&file, 0o600);
            super::replace_file(&file, b"kept private").unwrap();
            assert_eq!(std::fs::metadata(&file).unwrap().permissions().mode() & 0o777, 0o600);
            // A link stays a link, and what it points at gets the picture.
            let link = dir.join("link.png");
            symlink(&file, &link).unwrap();
            super::replace_file(&link, b"through the link").unwrap();
            assert!(link.symlink_metadata().unwrap().file_type().is_symlink());
            assert_eq!(std::fs::read(&file).unwrap(), b"through the link");
            // (root may write anything: these two say nothing then.)
            mode(&file, 0o444);
            if std::fs::OpenOptions::new().write(true).open(&file).is_err() {
                assert!(super::replace_file(&file, b"no").is_err(), "a read-only file");
                assert_eq!(std::fs::read(&file).unwrap(), b"through the link");
                mode(&file, 0o644);
                mode(&dir, 0o555);
                let res = super::replace_file(&file, b"written into");
                mode(&dir, 0o755);
                res.unwrap();
                assert_eq!(std::fs::read(&file).unwrap(), b"written into", "a folder that takes no new files");
            }
        }
        let _ = std::fs::remove_dir_all(&dir);
    }

    /// Some network and virtual drives can't flush a file: what was written is there all the same. A disk that turns
    /// out to be full, or gone, is another matter.
    #[test]
    fn a_drive_that_cannot_flush() {
        use std::io::{Error, ErrorKind};
        assert!(super::flushed(Ok(())).is_ok());
        assert!(super::flushed(Err(ErrorKind::Unsupported.into())).is_ok());
        assert!(super::flushed(Err(ErrorKind::InvalidInput.into())).is_ok());
        assert!(super::flushed(Err(ErrorKind::StorageFull.into())).is_err());
        #[cfg(windows)]
        {
            // "Incorrect function", "The request is not supported", "The parameter is incorrect".
            for code in [1, 50, 87] {
                assert!(super::flushed(Err(Error::from_raw_os_error(code))).is_ok(), "{code}");
            }
            // The network name went away, the disk is full, an error of the device.
            for code in [64, 112, 1117] {
                assert!(super::flushed(Err(Error::from_raw_os_error(code))).is_err(), "{code}");
            }
        }
        #[cfg(unix)]
        {
            // EINVAL, EOPNOTSUPP; ENOSPC, EIO.
            for code in [22, 95] {
                assert!(super::flushed(Err(Error::from_raw_os_error(code))).is_ok(), "{code}");
            }
            for code in [28, 5] {
                assert!(super::flushed(Err(Error::from_raw_os_error(code))).is_err(), "{code}");
            }
        }
    }
}
