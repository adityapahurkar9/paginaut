//! Selecting text: cargo run --release --example select_test -- <testfiles dir> <temp dir>
//! A flyer (two columns of short lines in a box, a row of tiles, a strip at the bottom) as text, and as a picture whose
//! words are recognized: a short drag over a word takes that word's letters, wherever on it (or just beside it) it begins.
use paginaut_lib::engine::{ocr::Models, Doc, Engine};
use std::fmt::Write as _;
use std::sync::mpsc;

const LEFT: [&str; 6] = ["Cotton Fabrics", "Kurta Fabrics, Terry Towels", "Dyed Poplin", "Yarn Dyed Checks and Stripes", "Denim", "Printed Voile"];
const RIGHT: [&str; 6] = ["Bed Linen and Curtains", "School Uniforms", "Export Quality Finishing", "Canvas", "Bulk Orders Welcome", "Same Day Dispatch"];

fn flyer() -> String {
    let mut s = String::from("0.93 0.95 0.99 rg 0 0 595 842 re f 0.1 0.2 0.5 rg BT /F2 34 Tf 60 760 Td (Sunrise Textile Mills) Tj ET\n1 1 1 rg 40 470 515 250 re f 0.2 0.2 0.2 RG 2 w 40 470 515 250 re S\n0 0 0 rg\n");
    // The columns' lines aren't level with each other, and one is in larger letters.
    for (i, l) in LEFT.iter().enumerate() {
        let _ = writeln!(s, "BT /F1 {} Tf 60 {} Td ({l}) Tj ET", if i == 0 { 22 } else { 14 }, 685 - i as i32 * 38);
    }
    for (i, r) in RIGHT.iter().enumerate() {
        let _ = writeln!(s, "BT /F2 13 Tf 330 {} Td ({r}) Tj ET", 677 - i as i32 * 38);
    }
    for i in 0..4 {
        let x = 45 + i * 128;
        let _ = writeln!(s, "0.{} 0.5 0.4 rg {x} 260 118 160 re f 1 1 1 rg BT /F2 15 Tf {} 275 Td (Tile {}) Tj ET", 2 + i * 2, x + 30, ["One", "Two", "Three", "Four"][i]);
    }
    s.push_str("0.1 0.2 0.5 rg 0 40 595 60 re f 1 1 1 rg BT /F1 16 Tf 60 64 Td (Call our office on weekdays between nine and five) Tj ET\n");
    let mut out = String::from("%PDF-1.7\n1 0 obj <</Type/Catalog/Pages 2 0 R>> endobj\n2 0 obj <</Type/Pages/Kids[3 0 R]/Count 1>> endobj\n3 0 obj <</Type/Page/Parent 2 0 R/MediaBox[0 0 595 842]/Contents 4 0 R/Resources<</Font<</F1<</Type/Font/Subtype/Type1/BaseFont/Helvetica>>/F2<</Type/Font/Subtype/Type1/BaseFont/Helvetica-Bold>>>>>>>> endobj\n");
    let _ = write!(out, "4 0 obj <</Length {}>> stream\n{s}\nendstream endobj\ntrailer <</Root 1 0 R/Size 5>>\n%%EOF\n", s.len());
    out
}

/// (words, x0, y0, x1, y1) of each word of a page.
fn words(d: &Doc) -> Vec<(String, [f32; 4])> {
    let v: serde_json::Value = serde_json::from_str(&d.words_json(0).unwrap()).unwrap();
    let n = |x: &serde_json::Value| x.as_f64().unwrap() as f32;
    v.as_array().unwrap().iter().map(|w| (w[0].as_str().unwrap().to_string(), [n(&w[1]), n(&w[2]), n(&w[3]), n(&w[4])])).collect()
}

/// Drags over every word of `at`, and how many of them take anything but letters of the line it's in.
fn wrong(d: &Doc, at: &[(String, [f32; 4])], lines: &[String]) -> (usize, usize, String) {
    let b = d.bounds(0).unwrap();
    let text = d.text(0).unwrap();
    let t = text.lock();
    let (mut n, mut bad, mut first) = (0, 0, String::new());
    for (w, r) in at {
        let h = r[3] - r[1];
        // From above the letters to under them (nearer to them than to any other line).
        for f in [-0.15, 0.05, 0.3, 0.5, 0.7, 0.95, 1.15] {
            for (from, to) in [(r[0] + 1.0, r[0] + (r[2] - r[0]) * 0.5), (r[2] - 1.0, r[0] + 2.0)] {
                let y = r[1] + h * f;
                let (p, q) = ([from, y], [to, y + 0.5]);
                let got = t.copy(&b, p, q);
                let quads = t.highlight(&b, p, q);
                n += 1;
                let line = lines.iter().find(|l| l.contains(w.as_str())).unwrap();
                let near = quads.iter().all(|k| k[1] < r[3] + h && k[5] > r[1] - h && k[0] > r[0] - h && k[2] < r[2] + h);
                if quads.len() != 1 || !near || got.trim().is_empty() || !line.contains(got.trim()) {
                    bad += 1;
                    if bad < 6 {
                        first += &format!("; on {w:?} {r:.0?} at {f}: {:?} in {} pieces", got.chars().take(70).collect::<String>(), quads.len());
                    }
                }
            }
        }
    }
    (n, bad, first)
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let tmp = &args[2];
    std::fs::create_dir_all(tmp).unwrap();
    let engine = Engine::new(4, 64 << 20).unwrap();
    let mut failures = 0;
    let mut check = |name: &str, ok: bool, detail: String| {
        println!("{} {name}: {detail}", if ok { "PASS" } else { "FAIL" });
        if !ok {
            failures += 1;
        }
    };
    let p = format!("{tmp}/flyer.pdf");
    std::fs::write(&p, flyer()).unwrap();
    let info = engine.open(&p).unwrap();
    let d = engine.doc(info.doc_id).unwrap();
    let at = words(&d);
    let mut lines: Vec<String> = LEFT.iter().chain(&RIGHT).map(|s| s.to_string()).collect();
    lines.extend(["Sunrise Textile Mills", "Tile One", "Tile Two", "Tile Three", "Tile Four", "Call our office on weekdays between nine and five"].map(String::from));
    let (n, bad, first) = wrong(&d, &at, &lines);
    check("a flyer's own text", bad == 0, format!("{bad} of {n} drags wrong{first}"));

    // Double and triple clicks, and drags that end in the space beside the text.
    let bounds = d.bounds(0).unwrap();
    let of = |w: &str| at.iter().find(|(x, _)| x == w).unwrap().1;
    {
        let text = d.text(0).unwrap();
        let t = text.lock();
        let snapped = |p: [f32; 2], mode: i32| {
            let q = t.snap(&bounds, p, p, mode).unwrap_or_default();
            t.copy(&bounds, [q[0] + 0.1, (q[1] + q[5]) / 2.0], [q[6] - 0.1, (q[3] + q[7]) / 2.0])
        };
        let dyed = of("Dyed");
        let got = [snapped([dyed[0] + 2.0, dyed[1] + 1.0], 1), snapped([dyed[2] - 1.0, dyed[3] - 1.0], 1), snapped([dyed[0] + 9.0, dyed[3] - 1.0], 2)];
        check("double click a word, triple click a line", got == ["Dyed", "Dyed", "Dyed Poplin"], format!("{got:?}"));
        let c = of("Cotton");
        let got = t.copy(&bounds, [c[0] + 0.5, c[1] + 4.0], [280.0, c[1] + 6.0]);
        check("a drag past a line's end", got.trim() == "Cotton Fabrics", format!("{got:?}"));
        let v = of("Voile");
        let got = t.copy(&bounds, [of("Printed")[0] + 0.5, v[1] + 4.0], [70.0, v[3] + 25.0]);
        check("a drag below a column", got.trim() == "Printed Voile", format!("{got:?}"));
        let got = t.copy(&bounds, [c[0] + 0.5, c[1] + 4.0], [of("Terry")[2], of("Terry")[1] + 5.0]);
        check("a drag over two lines", got == "Cotton Fabrics\r\nKurta Fabrics, Terry", format!("{got:?}"));
    }

    // The same flyer as a picture, its words recognized.
    let tess = concat!(env!("CARGO_MANIFEST_DIR"), "/../native/tessdata/eng.traineddata");
    if std::path::Path::new(tess).exists() {
        let png = format!("{tmp}/flyer.png");
        std::fs::write(&png, d.area_data(0, [0.0, 0.0, 595.0, 842.0], 0, "png", 200.0).unwrap()).unwrap();
        let pic = engine.open(&png).unwrap();
        let scan = format!("{tmp}/flyer-scan.pdf");
        let saved = engine.save(pic.doc_id, vec![0], vec![0], Some(scan)).unwrap();
        let s = engine.doc(saved.doc_id).unwrap();
        let (b, sb) = (d.bounds(0).unwrap(), s.bounds(0).unwrap());
        let k = (sb[2] - sb[0]) / (b[2] - b[0]);
        s.forms_init().unwrap();
        let (tx, rx) = mpsc::channel();
        let models = Models { langs: "eng".into(), files: vec![("eng".into(), tess.into())] };
        engine.ocr(saved.doc_id, vec![0], models, false, 77, |_, _| {}, move |end| tx.send(end).unwrap()).unwrap();
        let end = rx.recv().unwrap();
        let read = words(&s);
        if std::env::var("SELECT_DUMP").is_ok() {
            for (w, r) in &read {
                println!("  {w:?} {r:?}");
            }
        }
        // Only words read as they are printed (a tile's label can be misread), where they are printed.
        let there: Vec<(String, [f32; 4])> = at.iter().map(|(w, r)| (w.clone(), r.map(|v| v * k))).filter(|(w, r)| read.iter().any(|(x, q)| x == w && (q[0] - r[0]).abs() < 12.0 * k && q[1] < r[3] && q[3] > r[1])).collect();
        check("the picture's words are read in place", there.len() * 10 >= at.len() * 8, format!("{} words read, {} of {} in place", end.words, there.len(), at.len()));
        let (n, bad, first) = wrong(&s, &there, &lines);
        check("a flyer's recognized text", bad == 0, format!("{bad} of {n} drags wrong{first}"));
        let saved = engine.save(saved.doc_id, vec![0], vec![0], Some(format!("{tmp}/flyer-read.pdf"))).unwrap();
        let (n, bad, first) = wrong(&engine.doc(saved.doc_id).unwrap(), &there, &lines);
        check("the same, saved and opened again", bad == 0, format!("{bad} of {n} drags wrong{first}"));
    }

    println!("{}", if failures == 0 { "ALL PASSED".to_string() } else { format!("{failures} FAILED") });
    std::process::exit(failures);
}
