//! Whether the pages of a signed file were changed after the signature, on files made to fool that check:
//! cargo run --release --example sigpages_test -- <testfiles dir, not used> <temp dir>
//! The files are written by hand, byte by byte. Their signature is only a dictionary with a byte range: whether it
//! holds is checked elsewhere (dsc_test); this is about what was added to the file after it.
use paginaut_lib::engine::Engine;
use serde_json::Value;

/// One version of a file: its objects (number, and what's between "obj" and "endobj").
type Objects<'a> = Vec<(u32, String)>;

fn stream(dict: &str, data: &str) -> String {
    format!("<<{dict}/Length {}>>\nstream\n{data}\nendstream", data.len())
}

/// A file being built up, version by version. `bias`: how many bytes stand before its "%PDF".
struct File {
    bytes: Vec<u8>,
    bias: usize,
    last: usize,
    size: u32,
}

impl File {
    fn new(before: &str) -> File {
        let mut bytes = before.as_bytes().to_vec();
        let bias = bytes.len();
        bytes.extend(b"%PDF-1.7\n");
        File { bytes, bias, last: 0, size: 1 }
    }

    /// Adds a version with these objects, `table` entries besides (number, offset; None: freed), and more in the trailer.
    fn add(&mut self, objects: &Objects, table: &[(u32, Option<usize>)], trailer: &str) -> Vec<(u32, usize)> {
        let mut at = Vec::new();
        for (n, body) in objects {
            at.push((*n, self.bytes.len() - self.bias));
            self.bytes.extend(format!("{n} 0 obj\n{body}\nendobj\n").bytes());
        }
        let xref = self.bytes.len() - self.bias;
        let mut t = String::from("xref\n");
        if self.last == 0 {
            t += "0 1\n0000000000 65535 f \n";
        }
        for (n, ofs) in at.iter().map(|(n, o)| (*n, Some(*o))).chain(table.iter().copied()) {
            t += &match ofs {
                Some(o) => format!("{n} 1\n{o:010} 00000 n \n"),
                None => format!("{n} 1\n0000000000 00001 f \n"),
            };
            self.size = self.size.max(n + 1);
        }
        t += &format!("trailer\n<</Size {}/Root 1 0 R{}{trailer}>>\nstartxref\n{xref}\n%%EOF\n", self.size, if self.last > 0 { format!("/Prev {}", self.last) } else { String::new() });
        self.bytes.extend(t.bytes());
        self.last = xref;
        at
    }

    /// Says in the signature that it covers the file as it is now.
    fn sign(&mut self) {
        let end = self.bytes.len();
        let want = b"[0 1 2 0000000000]";
        let at = self.bytes.windows(want.len()).position(|w| w == want).expect("the byte range");
        self.bytes[at..at + want.len()].copy_from_slice(format!("[0 1 2 {:010}]", end - 2).as_bytes());
    }
}

const PAGE: &str = "/Type/Page/Parent 2 0 R/MediaBox[0 0 300 300]/Annots[20 0 R]";
const RES: &str = "<</Font 30 0 R/XObject<</P 12 0 R/Parent 13 0 R/Metadata 14 0 R/X 15 0 R>>/ColorSpace<</CS 16 0 R>>/Properties<</L1 17 0 R/L2 18 0 R>>>>";
const LAYERS: &str = "/OCProperties<</OCGs[17 0 R 18 0 R]/D<</OFF[18 0 R]>>>>";

fn form(res: &str, text: &str) -> String {
    stream(&format!("/Type/XObject/Subtype/Form/BBox[0 0 300 300]{res}"), text)
}

/// The signed version: one page (two with `pages`), whose content and resources are of every kind looked at below.
fn base() -> Objects<'static> {
    vec![
        (1, format!("<</Type/Catalog/Pages 2 0 R/AcroForm<</Fields[20 0 R]/SigFlags 3/DR<</Font 30 0 R>>>>{LAYERS}>>")),
        (2, "<</Type/Pages/Kids[3 0 R 4 0 R]/Count 2>>".into()),
        (3, format!("<<{PAGE}/Contents[10 0 R 11 0 R 99 0 R]/Resources 9 0 R>>")),
        (4, "<</Type/Page/Parent 2 0 R/MediaBox[0 0 300 300]/Contents 10 0 R/Resources 9 0 R>>".into()),
        (9, RES.into()),
        (10, stream("", "BT /F1 12 Tf 20 200 Td (I owe you 10) Tj ET /P Do /Parent Do /Metadata Do /X Do")),
        (11, stream("", "/OC /L1 BDC 0 0 9 9 re f EMC /OC /L2 BDC 20 0 9 9 re f EMC")),
        (12, form("/Resources<<>>", "0 0 1 1 re f")),
        (13, form("/Resources<<>>", "0 0 2 2 re f")),
        (14, form("/Resources<<>>", "0 0 3 3 re f")),
        (15, form("/Resources<</XObject<</Y 12 0 R>>>>", "/Y Do")),
        (16, "[/ICCBased 19 0 R]".into()),
        (17, "<</Type/OCG/Name(One)>>".into()),
        (18, "<</Type/OCG/Name(Two)>>".into()),
        (19, stream("/N 3", "not a real profile")),
        (20, "<</Type/Annot/Subtype/Widget/FT/Sig/T(Sig)/Rect[0 0 0 0]/P 3 0 R/F 132/V 21 0 R>>".into()),
        (21, "<</Type/Sig/Filter/Adobe.PPKLite/SubFilter/adbe.pkcs7.detached/ByteRange[0 1 2 0000000000]/Contents<00>>>".into()),
        (30, "<</F1 31 0 R>>".into()),
        (31, "<</Type/Font/Subtype/Type1/BaseFont/Helvetica>>".into()),
    ]
}

fn signed(before: &str, objects: &Objects) -> File {
    let mut f = File::new(before);
    f.add(objects, &[], "");
    f.sign();
    f
}

fn main() {
    let tmp = std::env::args().nth(2).expect("a folder for the files");
    std::fs::create_dir_all(&tmp).unwrap();
    let engine = Engine::new(2, 64 << 20).unwrap();
    let mut failures = 0;
    let judge = |name: &str, bytes: &[u8]| -> String {
        let p = format!("{tmp}/{}.pdf", name.replace(|c: char| !c.is_ascii_alphanumeric(), "-"));
        std::fs::write(&p, bytes).unwrap();
        let info = match engine.open(&p) {
            Ok(i) => i,
            Err(e) => return format!("couldn't be opened: {e}"),
        };
        let list: Vec<Value> = serde_json::from_str(&engine.sigs_json(info.doc_id).unwrap()).unwrap();
        engine.close(info.doc_id);
        match list.first() {
            Some(s) if s["signed"] == true => format!("{}{}", s["pages"].as_str().unwrap_or("?"), if s["changed"] == true { "" } else { ", nothing added" }),
            _ => "no signature found".into(),
        }
    };
    let mut check = |name: &str, f: &File, want: &[&str]| {
        let t = std::time::Instant::now();
        let got = judge(name, &f.bytes);
        let ok = want.contains(&got.as_str()) && t.elapsed().as_secs() < 5;
        println!("{} {name}: {got} ({} ms)", if ok { "PASS" } else { "FAIL" }, t.elapsed().as_millis());
        if !ok {
            failures += 1;
        }
    };
    let same: &[&str] = &["same"];
    let changed: &[&str] = &["changed"];
    let warned: &[&str] = &["changed", "unknown"];

    check("as signed", &signed("", &base()), &["same, nothing added"]);
    // One object written again after signing.
    let after = |n: u32, body: String| {
        let mut f = signed("", &base());
        f.add(&vec![(n, body)], &[], "");
        f
    };

    // What may be added.
    check("a comment", &after(3, format!("<<{}/Contents[10 0 R 11 0 R 99 0 R]/Resources 9 0 R>>", PAGE.replace("20 0 R]", "20 0 R 40 0 R]"))), same);
    check("an object nothing uses", &after(50, "(hello)".into()), same);
    check("the same content written again", &after(10, base()[5].1.clone()), same);
    check("numbers written another way", &after(4, "<</Type/Page/Parent 2 0 R/MediaBox[0.0 0 300.00 300]/CropBox[0 0 300 300]/Contents[10 0 R]/Resources 9 0 R>>".into()), same);
    check("a font added for a form", &after(30, "<</F1 31 0 R/Helv 41 0 R>>".into()), same);
    // MuPDF wrote outside its table for a number the file doesn't have (patched in build-mupdf.ps1).
    check("a font that isn't there, far past the last object", &after(30, "<</F1 31 0 R/Helv 8000000 0 R>>".into()), same);
    let mut two = signed("", &base());
    two.add(&vec![(50, "(one)".into())], &[], "");
    two.add(&vec![(51, "(two)".into())], &[], "");
    check("two updates that change nothing", &two, same);

    // Ordinary changes.
    let text = "BT /F1 12 Tf 20 200 Td (I owe you 99) Tj ET /P Do /Parent Do /Metadata Do /X Do";
    check("new content", &after(10, stream("", text)), changed);
    check("a page turned", &after(4, "<</Type/Page/Parent 2 0 R/MediaBox[0 0 300 300]/Rotate 90/Contents 10 0 R/Resources 9 0 R>>".into()), changed);
    check("a page cropped", &after(4, "<</Type/Page/Parent 2 0 R/MediaBox[0 0 300 300]/CropBox[0 0 300 100]/Contents 10 0 R/Resources 9 0 R>>".into()), changed);
    check("a page scaled", &after(4, "<</Type/Page/Parent 2 0 R/MediaBox[0 0 300 300]/UserUnit 2/Contents 10 0 R/Resources 9 0 R>>".into()), changed);
    check("a page taken out", &after(2, "<</Type/Pages/Kids[3 0 R]/Count 1>>".into()), changed);
    check("pages swapped", &after(2, "<</Type/Pages/Kids[4 0 R 3 0 R]/Count 2>>".into()), changed);
    check("a page added and not counted", &after(2, "<</Type/Pages/Kids[3 0 R 4 0 R 4 0 R]/Count 2>>".into()), changed);
    check("a font changed", &after(31, "<</Type/Font/Subtype/Type1/BaseFont/Symbol>>".into()), changed);
    check("a font used taken out", &after(30, "<<>>".into()), changed);
    check("a colour profile changed", &after(19, stream("/N 3", "another profile....")), changed);

    // Changes that say they are something else.
    for kind in ["/Type/Annot", "/Type/Page", "/Type/Pages", "/Type/Catalog", "/Type/Metadata", "/FT/Tx", "/PaginautOCR true"] {
        check(&format!("new content that says {kind}"), &after(10, stream(kind, text)), changed);
    }
    for (n, name) in [(12, "P"), (13, "Parent"), (14, "Metadata")] {
        check(&format!("a changed drawing named {name}"), &after(n, form("/Resources<<>>", "0 0 200 200 re f")), changed);
    }
    check("other layers shown", &after(1, base()[0].1.replace("/OFF[18 0 R]", "/OFF[17 0 R]")), changed);
    check("a layer hidden by its own object", &after(18, "<</Type/OCG/Name(Two)/Usage<</View<</ViewState/ON>>>>>>".into()), changed);

    // Content the signed page refers to and that wasn't there.
    check("missing content supplied", &after(99, stream("", "0 0 300 300 re f")), changed);
    let mut wants = base();
    wants[5].1 = stream("", "BT /N#65w 12 Tf (x) Tj ET");
    let mut f = signed("", &wants);
    f.add(&vec![(30, "<</F1 31 0 R/New 41 0 R>>".into()), (41, "<</Type/Font/Subtype/Type1/BaseFont/Symbol>>".into())], &[], "");
    check("a missing font supplied", &f, changed);
    let mut borrower = base();
    borrower[7].1 = form("", "BT /New 12 Tf (x) Tj ET");
    let mut f = signed("", &borrower);
    f.add(&vec![(30, "<</F1 31 0 R/New 31 0 R>>".into())], &[], "");
    check("a missing font supplied to a drawing", &f, changed);
    check("a default colour space added", &after(9, RES.replace("/CS 16 0 R", "/CS 16 0 R/DefaultRGB 16 0 R")), changed);

    // Only the table changes: an older version of an object, or none.
    let mut f = File::new("");
    let old = f.add(&base(), &[], "");
    let old = old.iter().find(|(n, _)| *n == 10).unwrap().1;
    f.add(&vec![(10, stream("", text))], &[], "");
    f.sign();
    let whole = f.bytes.len();
    f.add(&vec![], &[(10, Some(old))], "");
    check("pointed back at an older version", &f, changed);
    f.bytes.truncate(whole);
    f.bytes.extend(b"\n\n");
    check("only empty lines added", &f, same);
    let mut f = signed("", &base());
    f.add(&vec![], &[(11, None)], "");
    check("content freed", &f, changed);
    let mut f = signed("", &base());
    f.add(&vec![(10, stream("", text))], &[], "");
    f.add(&vec![], &[], "");
    check("an empty update after the change", &f, changed);

    // Other bytes before the file's own start.
    let mut f = signed(&"x".repeat(900), &base());
    check("bytes before the header, as signed", &f, &["same, nothing added"]);
    f.add(&vec![(10, stream("", text))], &[], "");
    check("bytes before the header, new content", &f, changed);

    // Deep and looping.
    let mut deep = base();
    let decoy = format!("{}15 0 R{}", "[".repeat(99), "]".repeat(99));
    deep[4].1 = RES.replace("<</Font", &format!("<</Decoy {decoy}/Font"));
    let mut f = signed("", &deep);
    f.add(&vec![(12, form("/Resources<<>>", "0 0 200 200 re f"))], &[], "");
    check("reached by a deep way first", &f, changed);
    let mut deep = base();
    for n in 100..180 {
        deep.push((n, form(&format!("/Resources<</XObject<</X {} 0 R>>>>", n + 1), "/X Do")));
    }
    deep.push((180, form("/Resources<<>>", "0 0 1 1 re f")));
    deep[4].1 = RES.replace("/X 15 0 R", "/X 100 0 R");
    let mut f = signed("", &deep);
    f.add(&vec![(180, form("/Resources<<>>", "0 0 200 200 re f"))], &[], "");
    check("eighty drawings inside each other", &f, changed);
    let mut tree = base();
    tree[1].1 = "<</Type/Pages/Kids[200 0 R 4 0 R]/Count 2>>".into();
    for n in 200..300 {
        tree.push((n, format!("<</Type/Pages/Kids[{} 0 R]/Count 1>>", if n == 299 { 3 } else { n + 1 })));
    }
    let mut f = signed("", &tree);
    f.add(&vec![(3, format!("<<{PAGE}/Rotate 90/Contents[10 0 R 11 0 R 99 0 R]/Resources 9 0 R>>"))], &[], "");
    check("a page a hundred levels down turned", &f, changed);
    let mut looped = base();
    looped[1].1 = "<</Type/Pages/Kids[5 0 R 5 0 R]/Count 2>>".into();
    looped.push((5, "<</Type/Pages/Parent 2 0 R/Kids[5 0 R 5 0 R]/Count 2>>".into()));
    let mut f = signed("", &looped);
    f.add(&vec![(2, "<</Type/Pages/Kids[3 0 R 4 0 R]/Count 2>>".into())], &[], "");
    check("a looping page tree when signed", &f, warned);

    // What can't be read isn't called the same.
    let mut f = signed("", &base());
    f.add(&vec![(10, stream("", text)), (12, "<</Broken".into())], &[], "");
    check("an unreadable object besides", &f, warned);
    check("only an unreadable object", &after(12, "<</Broken".into()), warned);
    let mut f = signed("", &base());
    f.add(&vec![(10, stream("", text))], &[], "");
    let at = f.bytes.windows(9).rposition(|w| w == b"startxref").unwrap();
    f.bytes.truncate(at);
    f.bytes.extend(b"startxref\n7\n%%EOF\n");
    check("a damaged table", &f, warned);

    println!("{}", if failures == 0 { "ALL PASSED".to_string() } else { format!("{failures} FAILED") });
    std::process::exit(failures);
}
