//! Redaction: cargo run --release --example redact_test -- <testfiles dir> <temp dir>
//! Works on copies; never touches the originals.
use paginaut_lib::engine::{Engine, RedactMark, SearchOptions};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Arc;

/// A PDF from its objects (the first is the catalog; None: not there).
fn pdf(objects: &[&str]) -> Vec<u8> {
    let mut out = "%PDF-1.7\n".to_string();
    for (i, o) in objects.iter().enumerate() {
        out += &format!("{} 0 obj {o} endobj\n", i + 1);
    }
    out += &format!("trailer <</Root 1 0 R/Size {}>>\n%%EOF\n", objects.len() + 1);
    out.into_bytes()
}

fn stream(dict: &str, content: &str) -> String {
    format!("<<{dict}/Length {}>> stream\n{content}\nendstream", content.len())
}

/// `word` is somewhere in the file: as it is, in its compressed streams, or as UTF-16 in either.
fn has(path: &str, word: &str) -> bool {
    use std::io::Read;
    let raw = std::fs::read(path).unwrap();
    let mut all = raw.clone();
    let mut at = 0;
    while let Some(i) = raw[at..].windows(6).position(|w| w == b"stream") {
        at += i + 6;
        let from = at + raw[at..].iter().take(2).take_while(|b| matches!(b, b'\r' | b'\n')).count();
        let mut part = Vec::new();
        // (What isn't compressed that way is in `raw` already.)
        let _ = flate2::read::ZlibDecoder::new(&raw[from..]).read_to_end(&mut part);
        all.push(b'\n');
        all.extend(part);
    }
    let wide: Vec<u8> = word.encode_utf16().flat_map(u16::to_be_bytes).collect();
    let hex = |b: &[u8]| b.iter().map(|b| format!("{b:02x}")).collect::<String>().into_bytes();
    let lower = all.to_ascii_lowercase();
    let within = |hay: &[u8], n: &[u8]| hay.windows(n.len()).any(|w| w == n);
    within(&all, word.as_bytes()) || within(&all, &wide) || within(&lower, &hex(&wide)) || within(&lower, &hex(word.as_bytes()))
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let (dir, tmp) = (&args[1], &args[2]);
    std::fs::create_dir_all(tmp).unwrap();
    let engine = Engine::new(4, 64 << 20).unwrap();
    let mut failures = 0;
    let mut check = |name: &str, ok: bool, detail: String| {
        println!("{} {name}: {detail}", if ok { "PASS" } else { "FAIL" });
        if !ok {
            failures += 1;
        }
    };
    let p = format!("{tmp}/text.pdf");
    std::fs::copy(format!("{dir}/text-1000.pdf"), &p).unwrap();
    let info = engine.open(&p).unwrap();
    let d = engine.doc(info.doc_id).unwrap();
    d.forms_init().unwrap();
    let [w, h] = engine.page_sizes(info.doc_id).unwrap()[0];
    let words = |t: &str| t.split_whitespace().collect::<Vec<_>>().join(" ");
    // Hits of a search on page 1 (searches run in the background, on copies of the file unless pages changed).
    let sid = AtomicUsize::new(9000);
    let hits_on_first = |needle: &str| -> usize {
        let (tx, rx) = std::sync::mpsc::channel();
        let n = Arc::new(AtomicUsize::new(0));
        let n2 = n.clone();
        let opts = SearchOptions { match_case: true, ..Default::default() };
        engine
            .search(info.doc_id, needle.to_string(), opts, sid.fetch_add(1, Ordering::Relaxed) as u64, move |i, h| {
                if i == 0 {
                    n2.fetch_add(h.quads.len(), Ordering::Relaxed);
                }
            }, |_, _| {}, move |_| {
                let _ = tx.send(());
            })
            .unwrap();
        rx.recv().unwrap();
        n.load(Ordering::Relaxed)
    };

    // A comment that fails half-way (its picture isn't one) leaves nothing behind: no change, no undo step.
    let bad = paginaut_lib::engine::mupdf::AnnotEdit { rect: Some([20.0, 20.0, 120.0, 80.0]), image: Some(b"not a picture".to_vec()), ..Default::default() };
    let failed = d.annot_edit(0, None, Some("Stamp"), bad, false, "Tester").is_err();
    let stamps = d.annots_json(0).unwrap().matches("\"Stamp\"").count();
    check("failed comment leaves nothing", failed && !d.has_changes() && stamps == 0, format!("failed {failed}, changed {}, stamps {stamps}", d.has_changes()));

    // A text mark on the first body line of page 1, an area mark on page 2, one on page 3 to cover.
    let body = d.paragraphs(0).unwrap().into_iter().max_by_key(|p| p.l.len()).unwrap();
    let l = body.l[0];
    let line = [l[0], l[1], l[2], l[3]];
    let before = words(&d.area_text(0, line).unwrap());
    let needle: String = words(&d.paragraphs(0).unwrap().into_iter().max_by_key(|p| p.l.len()).unwrap().t).chars().take(24).collect();
    let found_before = hits_on_first(needle.trim());
    let area = [50.0, 300.0, 400.0, 400.0];
    let area_before = words(&d.area_text(1, area).unwrap());
    let quad = vec![l[0], l[1], l[2], l[1], l[0], l[3], l[2], l[3]];
    let n = d.redact_mark(&[RedactMark { page: 0, quads: quad, rect: None }, RedactMark { page: 1, quads: vec![], rect: Some(area) }], "Tester").unwrap();
    check("marks added", n == 2 && d.redaction_pages().unwrap() == vec![(0, 1), (1, 1)], format!("{:?}", d.redaction_pages()));
    check("marks alone change nothing", words(&d.area_text(0, line).unwrap()) == before, String::new());

    let r = d.redact_apply(false, [0.0, 0.0, 0.0], "REDACTED").unwrap();
    check("applied", r.pages == 2 && r.marks == 2 && r.left == 0, format!("{} pages, {} marks, {} letters left", r.pages, r.marks, r.left));
    // The line's box overlaps its neighbours, so their words come along; the line's own must be gone.
    let own: String = words(&body.t).chars().take(60).collect();
    let after = words(&d.area_text(0, line).unwrap());
    check("line removed", after.contains("REDACTED") && !after.contains(own.trim()), format!("{own:?} gone from {after:?}"));
    let after2 = words(&d.area_text(1, area).unwrap());
    check("area removed", !after2.contains("dolor") && !after2.contains("amet") && !area_before.is_empty(), format!("{:?} -> {after2:?}", area_before.chars().take(40).collect::<String>()));
    let rest = words(&d.area_text(0, [0.0, 0.0, w, h]).unwrap());
    check("rest of the page kept", rest.contains("Page 1") && rest.split(' ').count() > 300, format!("{} words", rest.split(' ').count()));
    check("no marks left", d.redaction_pages().unwrap().is_empty(), String::new());
    // Search reads the pages as they are now, not the file on disk.
    let found_after = hits_on_first(needle.trim());
    check("search no longer finds removed text", found_after < found_before, format!("{needle:?}: {found_before} hits before, {found_after} after"));
    d.undo(false).unwrap();
    check("undo", words(&d.area_text(0, line).unwrap()) == before && d.redaction_pages().unwrap().len() == 2, String::new());
    d.undo(true).unwrap();

    // Cover only: the text is still there under the box.
    let cover = [50.0, 200.0, 300.0, 260.0];
    let under = words(&d.area_text(2, cover).unwrap());
    d.redact_mark(&[RedactMark { page: 2, quads: vec![], rect: Some(cover) }], "Tester").unwrap();
    let r = d.redact_apply(true, [0.1, 0.2, 0.6], "").unwrap();
    let still = words(&d.area_text(2, cover).unwrap());
    check("cover only keeps the text (not secure)", r.marks == 1 && still == under && !under.is_empty() && r.left > 0, format!("{} letters under", r.left));

    // Saved and reopened: the removed text isn't anywhere in the file.
    let n = info.page_count;
    let saved = engine.save(info.doc_id, (0..n).collect(), vec![0; n], None).unwrap();
    let d = engine.doc(saved.doc_id).unwrap();
    let after = words(&d.area_text(0, line).unwrap());
    check("after saving", after.contains("REDACTED") && !after.contains(own.trim()) && d.redaction_pages().unwrap().is_empty(), String::new());
    engine.close(saved.doc_id);

    // A scan: the picture's pixels under the box are replaced.
    let p = format!("{tmp}/scan.pdf");
    std::fs::copy(format!("{dir}/scan-300.pdf"), &p).unwrap();
    let info = engine.open(&p).unwrap();
    let d = engine.doc(info.doc_id).unwrap();
    d.forms_init().unwrap();
    let id0 = d.pictures(0, true).unwrap()[0].id.clone();
    d.redact_mark(&[RedactMark { page: 0, quads: vec![], rect: Some([60.0, 60.0, 300.0, 120.0]) }], "Tester").unwrap();
    let t = std::time::Instant::now();
    let r = d.redact_apply(false, [0.0, 0.0, 0.0], "").unwrap();
    let id1 = d.pictures(0, true).unwrap().first().map(|p| p.id.clone()).unwrap_or_default();
    check("scan pixels replaced", r.marks == 1 && id0 != id1 && !id1.is_empty(), format!("{} ms", t.elapsed().as_millis()));
    engine.close(info.doc_id);

    // Sanitize: attachments, comments, metadata, scripts; then hidden (OCR-style) text.
    let p = format!("{tmp}/files.pdf");
    std::fs::write(&p, "%PDF-1.7
1 0 obj <</Type/Catalog/Pages 2 0 R/Names<</EmbeddedFiles<</Names[(a.txt) 4 0 R]>>/JavaScript<</Names[(x) 6 0 R]>>>>/OpenAction 6 0 R>> endobj
2 0 obj <</Type/Pages/Kids[3 0 R]/Count 1>> endobj
3 0 obj <</Type/Page/Parent 2 0 R/MediaBox[0 0 300 300]/Contents 7 0 R/Resources<</Font<</F1<</Type/Font/Subtype/Type1/BaseFont/Helvetica>>>>>>/Annots[8 0 R]>> endobj
4 0 obj <</Type/Filespec/F(a.txt)/EF<</F 5 0 R>>>> endobj
5 0 obj <</Type/EmbeddedFile/Length 2>> stream
hi
endstream endobj
6 0 obj <</S/JavaScript/JS(app.alert(1))>> endobj
7 0 obj <</Length 88>> stream
BT /F1 12 Tf 20 200 Td (Seen text) Tj ET BT 3 Tr /F1 12 Tf 20 100 Td (Hidden words) Tj ET
endstream endobj
8 0 obj <</Type/Annot/Subtype/Text/Rect[10 10 30 30]/Contents(a note)>> endobj
trailer <</Root 1 0 R/Size 9/Info<</Title(Secret title)/Author(Someone)>>>>
%%EOF
").unwrap();
    let info = engine.open(&p).unwrap();
    let d = engine.doc(info.doc_id).unwrap();
    d.forms_init().unwrap();
    let all = |d: &paginaut_lib::engine::Doc| words(&d.area_text(0, [0.0, 0.0, 300.0, 300.0]).unwrap());
    check("sample has hidden text", all(&d).contains("Hidden words"), all(&d));
    let r = d.sanitize(1 | 2 | 4 | 8).unwrap();
    check("sanitized", r.meta >= 2 && r.scripts >= 2 && r.files == 1 && r.comments == 1, format!("meta {} scripts {} files {} comments {}", r.meta, r.scripts, r.files, r.comments));
    check("attachments gone", d.attachments().unwrap().is_empty() && d.properties().title.is_empty(), String::new());
    check("hidden text kept unless asked", all(&d).contains("Hidden words"), String::new());
    let r = d.sanitize(16).unwrap();
    let t = all(&d);
    check("hidden text removed, seen text kept", r.hidden >= 10 && !t.contains("Hidden") && t.contains("Seen text"), format!("{} letters, {t:?}", r.hidden));
    d.undo(false).unwrap();
    check("undo", all(&d).contains("Hidden words"), String::new());
    engine.close(info.doc_id);

    // A tagged file says its text a second time, in its structure (ActualText, Alt): what's redacted goes from there too.
    let tagged = format!("{tmp}/tagged.pdf");
    let content = "/Span <</MCID 0>> BDC BT /F1 12 Tf 20 200 Td (Account 4417 ok) Tj ET EMC";
    std::fs::write(&tagged, format!("%PDF-1.7
1 0 obj <</Type/Catalog/Pages 2 0 R/MarkInfo<</Marked true>>/StructTreeRoot 5 0 R>> endobj
2 0 obj <</Type/Pages/Kids[3 0 R]/Count 1>> endobj
3 0 obj <</Type/Page/Parent 2 0 R/MediaBox[0 0 300 300]/StructParents 0/Contents 4 0 R/Resources<</Font<</F1<</Type/Font/Subtype/Type1/BaseFont/Helvetica>>>>>>>> endobj
4 0 obj <</Length {}>> stream
{content}
endstream endobj
5 0 obj <</Type/StructTreeRoot/K 6 0 R/ParentTree<</Nums[0[6 0 R]]>>>> endobj
6 0 obj <</Type/StructElem/S/Span/P 5 0 R/Pg 3 0 R/K 0/ActualText(Account 4417 ok)>> endobj
trailer <</Root 1 0 R/Size 7>>
%%EOF
", content.len())).unwrap();
    let info = engine.open(&tagged).unwrap();
    let d = engine.doc(info.doc_id).unwrap();
    d.forms_init().unwrap();
    d.redact_mark(&[RedactMark { page: 0, quads: vec![], rect: Some([67.5, 85.0, 93.0, 105.0]) }], "Tester").unwrap();
    d.redact_apply(false, [0.0, 0.0, 0.0], "").unwrap();
    let saved = engine.save(info.doc_id, vec![0], vec![0], None).unwrap();
    let t = words(&engine.doc(saved.doc_id).unwrap().area_text(0, [0.0, 0.0, 300.0, 300.0]).unwrap());
    engine.close(saved.doc_id);
    let raw = String::from_utf8_lossy(&std::fs::read(&tagged).unwrap()).into_owned();
    let actual = raw.split("/ActualText").nth(1).map(|s| s.chars().take(24).collect::<String>()).unwrap_or_default();
    check("redacted text gone from the tags", !raw.contains("4417") && actual.contains("Account") && t.contains("Account") && !t.contains("4417"), format!("page {t:?}, ActualText {actual:?}"));

    // Every place a PDF can say its text a second time: the word that's redacted is gone from all of the saved file, and
    // undo has it back. What the redaction doesn't touch stays.
    {
        let font = "/Font<</F1<</Type/Font/Subtype/Type1/BaseFont/Helvetica>>>>";
        let show = "BT /F1 12 Tf 20 200 Td (Account 4417 ok) Tj ET";
        let only = "BT /F1 12 Tf 70 200 Td (4417) Tj ET";
        // (Near the page's foot, away from the mark.)
        let kept = "/Span <</MCID 1>> BDC BT /F1 12 Tf 20 50 Td (Kept) Tj ET EMC /Span <</ActualText(Inline kept)>> BDC BT /F1 12 Tf 20 30 Td (Also) Tj ET EMC";
        // `tag`: what the tag of MCID 0 says (6 0 obj); `up`: the tag above it (7); `other`: object 9; `more`: 10 on.
        let build = |content: &str, res: &str, tag: &str, up: &str, more: &[String]| {
            let page = |n: usize| format!("<</Type/Page/Parent 2 0 R/MediaBox[0 0 300 300]/StructParents {n}/Contents 4 0 R/Resources<<{font}{res}>>/Annots[]>>");
            let mut o = vec![
                "<</Type/Catalog/Pages 2 0 R/MarkInfo<</Marked true>>/StructTreeRoot 5 0 R>>".to_string(),
                "<</Type/Pages/Kids[3 0 R]/Count 1>>".into(),
                page(0),
                stream("", &format!("{content} {kept}")),
                "<</Type/StructTreeRoot/K 7 0 R/ParentTree<</Nums[0[6 0 R 8 0 R]1 9 0 R 2[9 0 R]]>>>>".into(),
                format!("<</Type/StructElem/S/Span/P 7 0 R/Pg 3 0 R/K 0{tag}>>"),
                format!("<</Type/StructElem/S/P/P 5 0 R/K[6 0 R 8 0 R 9 0 R]{up}>>"),
                "<</Type/StructElem/S/Span/P 7 0 R/Pg 3 0 R/K 1/ActualText(Tag kept)>>".into(),
            ];
            o.extend(more.iter().cloned());
            pdf(&o.iter().map(String::as_str).collect::<Vec<_>>())
        };
        let mc = |c: &str| format!("/Span <</MCID 0>> BDC {c} EMC");
        let none = "<</Type/StructElem/S/Span/P 7 0 R>>".to_string();
        let form = |dict: &str, c: &str| stream(&format!("/Type/XObject/Subtype/Form/BBox[0 0 300 300]{dict}/Resources<<{font}>>"), c);
        let picture = stream("/Type/XObject/Subtype/Image/Width 2/Height 2/BitsPerComponent 8/ColorSpace/DeviceGray", "abcd");
        let cases: Vec<(&str, Vec<u8>)> = vec![
            ("part of a tag, ActualText", build(&mc(show), "", "/ActualText(Account 4417 ok)", "", &[])),
            ("a whole tag, ActualText", build(&mc(only), "", "/ActualText(4417)", "", &[])),
            ("a whole tag, Alt", build(&mc(only), "", "/Alt(4417)", "", &[])),
            ("a whole tag, abbreviation and title", build(&mc(only), "", "/E(No 4417)/T(No 4417)", "", &[])),
            ("Alt that says it otherwise beside ActualText that matches", build(&mc(show), "", "/ActualText(Account 4417 ok)/Alt(No. 4417)", "", &[])),
            ("ActualText that says it twice", build(&mc(show), "", "/ActualText(Account 4417 ok, 4417)", "", &[])),
            ("UTF-16", build(&mc(only), "", "/ActualText<FEFF0034003400310037>", "", &[])),
            ("the tag above, ActualText", build(&mc(show), "", "", "/ActualText(Account 4417 ok Kept)", &[])),
            ("the tag above, Alt and a table's summary", build(&mc(show), "", "", "/Alt(About 4417)/A[<</O/Table/Summary(Sums of 4417)>>]", &[])),
            ("K as a dictionary", build(&mc(show), "", "/K<</Type/MCR/Pg 3 0 R/MCID 0>>/ActualText(Account 4417 ok)", "", &[]).to_vec()),
            ("in the content", build(&format!("/Span <</ActualText(Account 4417 ok)>> BDC {show} EMC"), "", "", "", &[])),
            ("in the content, around another tag", build(&format!("/P <</ActualText(4417)/Alt(4417)>> BDC /Span BMC {show} EMC EMC"), "", "", "", &[])),
            ("in the content, never closed", build(&format!("{} /P <</ActualText(4417)>> BDC {show}", ""), "", "", "", &[])),
            ("in named properties", build(&format!("/Span /P0 BDC {show} EMC"), "/Properties<</P0 10 0 R>>", "", "", &[none.clone(), "<</MCID 0/ActualText(Account 4417 ok)>>".into()])),
            ("in a form, the tag around it", build("/Span <</ActualText(4417)>> BDC /X0 Do EMC", "/XObject<</X0 10 0 R>>", "", "", &[none.clone(), form("", show)])),
            ("in a form, its tag in the page", build(&mc("/X0 Do"), "/XObject<</X0 10 0 R>>", "/ActualText(4417)", "", &[none.clone(), form("", show)])),
            ("a form that is a tag", build("/X0 Do", "/XObject<</X0 10 0 R>>", "", "", &["<</Type/StructElem/S/Figure/P 7 0 R/Alt(Card 4417)>>".into(), form("/StructParent 1", show)])),
            ("tags inside a form", build("/X0 Do", "/XObject<</X0 10 0 R>>", "", "", &["<</Type/StructElem/S/Span/P 7 0 R/K 0/ActualText(4417)>>".into(), form("/StructParents 2", &mc(only))])),
            ("a picture", build(&mc("q 60 0 0 40 60 190 cm /I0 Do Q"), "/XObject<</I0 10 0 R>>", "/Alt(Card 4417)", "", &[none.clone(), picture.clone()])),
            ("a picture, in the content", build("/Figure <</Alt(Card 4417)>> BDC q 60 0 0 40 60 190 cm /I0 Do Q EMC", "/XObject<</I0 10 0 R>>", "", "", &[none.clone(), picture])),
            ("a drawing", build(&mc("72 200 10 5 re f"), "", "/ActualText(4417)", "", &[])),
        ];
        for (name, bytes) in cases {
            // (A second K in the tag, for the case that has one: the first is taken out.)
            let bytes = if name.starts_with("K as") { String::from_utf8(bytes).unwrap().replace("/K 0/K<<", "/K<<").into_bytes() } else { bytes };
            let path = format!("{tmp}/copies.pdf");
            std::fs::write(&path, &bytes).unwrap();
            let before = has(&path, "4417");
            let info = engine.open(&path).unwrap();
            let d = engine.doc(info.doc_id).unwrap();
            d.forms_init().unwrap();
            d.redact_mark(&[RedactMark { page: 0, quads: vec![], rect: Some([67.5, 85.0, 93.0, 105.0]) }], "Tester").unwrap();
            let r = d.redact_apply(false, [0.0, 0.0, 0.0], "").unwrap();
            // What the leftover check says must be so.
            let left = engine.leftovers(info.doc_id, &["4417".to_string()], 7000).unwrap();
            let copy = format!("{tmp}/copies-undone.pdf");
            d.undo(false).unwrap();
            engine.save(info.doc_id, vec![0], vec![0], Some(copy.clone())).unwrap();
            let back = has(&copy, "4417");
            let d2 = engine.open(&path).unwrap();
            let d = engine.doc(d2.doc_id).unwrap();
            d.forms_init().unwrap();
            d.redact_mark(&[RedactMark { page: 0, quads: vec![], rect: Some([67.5, 85.0, 93.0, 105.0]) }], "Tester").unwrap();
            d.redact_apply(false, [0.0, 0.0, 0.0], "").unwrap();
            // (Over the file itself, where an ordinary change is only added at the end.)
            let out = path.clone();
            let saved = engine.save(d2.doc_id, vec![0], vec![0], None).unwrap();
            let t = words(&engine.doc(saved.doc_id).unwrap().area_text(0, [0.0, 0.0, 300.0, 300.0]).unwrap());
            engine.close(saved.doc_id);
            let after = has(&out, "4417");
            let kept = [has(&out, "Tag kept"), has(&out, "Inline kept"), t.contains("ept"), !t.contains("4417")];
            check(
                &format!("hidden copy gone: {name}"),
                before && !after && kept == [true; 4] && back && r.left == 0 && left.places.is_empty() && left.pages.is_empty(),
                format!("before {before}, after {after}, the rest stays {kept:?} ({t:?}), undo {back}, told {:?}", left.places),
            );
        }
    }

    // The check of the rest of the file: the removed words are found wherever else they are, each place by its kind; and
    // what only looks like them isn't.
    {
        let font = "/Resources<</Font<</F1<</Type/Font/Subtype/Type1/BaseFont/Helvetica>>>>>>";
        let xmp = stream("/Type/Metadata/Subtype/XML", "<x:xmpmeta><dc:title>Smith, 4417</dc:title></x:xmpmeta>");
        let page = |contents: usize, annots: &str| format!("<</Type/Page/Parent 2 0 R/MediaBox[0 0 300 300]/Contents {contents} 0 R{font}{annots}>>");
        let o: Vec<String> = vec![
            "<</Type/Catalog/Pages 2 0 R/Metadata 8 0 R/Outlines 9 0 R/StructTreeRoot 11 0 R/AcroForm<</Fields[14 0 R]>>/Names<</EmbeddedFiles<</Names[(a) 16 0 R]>>/JavaScript<</Names[(s) 17 0 R]>>/Dests<</Names[(place 4417) [3 0 R/Fit]]>>>>>>".into(),
            "<</Type/Pages/Kids[3 0 R 4 0 R 5 0 R]/Count 3>>".into(),
            page(6, "/Annots[13 0 R 14 0 R 15 0 R]"),
            page(7, ""),
            page(18, ""),
            stream("", "BT /F1 12 Tf 20 200 Td (Account 4417 ok) Tj ET"),
            stream("", "BT /F1 12 Tf 20 200 Td (Again 4417 here, not 44170) Tj ET"),
            xmp,
            "<</Type/Outlines/First 10 0 R/Last 10 0 R/Count 1>>".into(),
            "<</Title(Account 4417)/Parent 9 0 R/Dest[3 0 R/Fit]>>".into(),
            "<</Type/StructTreeRoot/K 12 0 R>>".into(),
            "<</Type/StructElem/S/Figure/P 11 0 R/Alt(Card 4417)>>".into(),
            "<</Type/Annot/Subtype/Text/Rect[10 10 30 30]/Contents(Ask about 4417)>>".into(),
            "<</Type/Annot/Subtype/Widget/FT/Tx/T(acct)/V(4417)/Rect[10 40 90 60]/P 3 0 R>>".into(),
            "<</Type/Annot/Subtype/Link/Rect[10 70 90 80]/A<</S/URI/URI(https://example.com/4417)>>>>".into(),
            "<</Type/Filespec/F(card 4417.txt)>>".into(),
            "<</S/JavaScript/JS(var a = 4417;)>>".into(),
            stream("", "BT /F1 12 Tf 20 200 Td (Total 144170, 44-17) Tj ET /Span <</ActualText(Hidden 4417)>> BDC BT /F1 12 Tf 20 100 Td (x) Tj ET EMC"),
            "<</Title(Statement 4417)>>".into(),
        ];
        let mut bytes = String::from_utf8(pdf(&o.iter().map(String::as_str).collect::<Vec<_>>())).unwrap();
        bytes = bytes.replace("trailer <<", "trailer <</Info 19 0 R");
        let path = format!("{tmp}/elsewhere.pdf");
        std::fs::write(&path, bytes).unwrap();
        let info = engine.open(&path).unwrap();
        let d = engine.doc(info.doc_id).unwrap();
        d.forms_init().unwrap();
        d.redact_mark(&[RedactMark { page: 0, quads: vec![], rect: Some([67.5, 85.0, 93.0, 105.0]) }], "Tester").unwrap();
        let r = d.redact_apply(false, [0.0, 0.0, 0.0], "").unwrap();
        check("removed words known", r.terms.words == ["4417"] && !r.terms.more, format!("{:?}", r.terms));
        let left = engine.leftovers(info.doc_id, &r.terms.words, 7001).unwrap();
        let mut kinds: Vec<String> = left.places.iter().map(|p| format!("{} {}", p.kind, p.page.map_or("-".into(), |p| p.to_string()))).collect();
        kinds.sort();
        kinds.dedup();
        let want = ["bookmark -", "comment 0", "details -", "field 0", "file -", "link 0", "other -", "script -", "tag -", "tag 2"];
        check("removed words found in every kind of place", kinds == want, format!("{kinds:?}"));
        let details = left.places.iter().filter(|p| p.kind == "details").count();
        check("both the title and XMP", details == 2, format!("{details}"));
        // (Page 3's own letters only have it inside longer numbers; its ActualText is what a copy of them would give.)
        check("other pages that have them", left.pages.iter().any(|p| p.0 == 1) && !left.pages.iter().any(|p| p.0 == 0) && left.unread.is_empty(), format!("{:?}", left.pages));
        check("a word that's nowhere", { let l = engine.leftovers(info.doc_id, &["Zebra".into()], 7002).unwrap(); l.pages.is_empty() && l.places.is_empty() }, String::new());
        // Sanitize takes the details, comments, scripts and attached files; the rest is told still.
        d.sanitize(1 | 2 | 4 | 8).unwrap();
        let left = engine.leftovers(info.doc_id, &r.terms.words, 7003).unwrap();
        check("after Sanitize", !left.places.iter().any(|p| ["details", "comment", "script", "file"].contains(&p.kind.as_str())), format!("{:?}", left.places.iter().map(|p| p.kind.as_str()).collect::<Vec<_>>()));
        engine.close(info.doc_id);
    }

    // Recognized text written into the page by a redaction: removing it leaves the hidden text the file came with.
    let layered = format!("{tmp}/files-ocr.pdf");
    {
        use paginaut_lib::engine::mupdf::Document;
        let doc = Document::open(&p).unwrap();
        let page = doc.load_page(0).unwrap();
        page.ocr_apply("BT\n3 Tr\n/PgnOCR 12 Tf\n1 0 0 -1 20 250 Tm\n<005200650061006400200062007900200075 0073>Tj\nET\n", &mut 0).unwrap();
        drop(page);
        doc.save_pdf(&layered, false).unwrap();
    }
    let info = engine.open(&layered).unwrap();
    let d = engine.doc(info.doc_id).unwrap();
    d.forms_init().unwrap();
    check("sample has both hidden texts", all(&d).contains("Hidden words") && all(&d).contains("Read by us"), all(&d));
    d.redact_mark(&[RedactMark { page: 0, quads: vec![], rect: Some([200.0, 200.0, 290.0, 290.0]) }], "Tester").unwrap();
    d.redact_apply(false, [0.0, 0.0, 0.0], "").unwrap();
    check("layer still counted after a redaction", d.ocr_layer_pages().unwrap() == 1 && all(&d).contains("Read by us"), all(&d));
    let n = d.remove_ocr().unwrap();
    let t = all(&d);
    check("only recognized text removed", n == 1 && d.ocr_layer_pages().unwrap() == 0 && !t.contains("Read by") && t.contains("Hidden words") && t.contains("Seen text"), t);
    engine.close(info.doc_id);

    // Whole words, in any script; and a match that runs over a line's end is one match.
    let p = format!("{tmp}/words.html");
    std::fs::write(
        &p,
        "<html><meta charset=utf-8><body><p>caf\u{e9} caf\u{e9}ine d\u{e9}caf\u{e9} (Caf\u{e9})</p><p>\u{43a}\u{43e}\u{442} \u{43a}\u{43e}\u{442}\u{44b}</p><p>la la cola la la</p><p>cat cats (cat)</p><p>one<br>two</p></body></html>",
    )
    .unwrap();
    let info = engine.open(&p).unwrap();
    let count = |needle: &str, opts: SearchOptions| -> (usize, usize) {
        let (tx, rx) = std::sync::mpsc::channel();
        let n = Arc::new((AtomicUsize::new(0), AtomicUsize::new(0)));
        let n2 = n.clone();
        engine
            .search(info.doc_id, needle.to_string(), opts, sid.fetch_add(1, Ordering::Relaxed) as u64, move |_, h| {
                n2.0.fetch_add(h.quads.len(), Ordering::Relaxed);
                n2.1.fetch_add(h.quads.iter().map(|q| q.len() / 8).sum::<usize>(), Ordering::Relaxed);
            }, |_, _| {}, move |_| {
                let _ = tx.send(());
            })
            .unwrap();
        rx.recv().unwrap();
        (n.0.load(Ordering::Relaxed), n.1.load(Ordering::Relaxed))
    };
    // (As search.ts sends it: engineSearch.)
    let edge = "(?:\\b|(?![0-9A-Za-z_]))";
    let whole = |q: &str, match_case: bool| count(&format!("{edge}(?:{q}){edge}"), SearchOptions { match_case, regex: true, whole_word: true, ..Default::default() }).0;
    let got = [whole("caf\u{e9}", false), whole("caf\u{e9}", true), whole("\u{43a}\u{43e}\u{442}", true), whole("la la", false), whole("cat|cats", false), whole("caf", false)];
    check("whole words in any script", got == [2, 1, 1, 2, 3, 0], format!("{got:?}"));
    let two = count("one two", SearchOptions::default());
    check("a match over two lines is one", two == (1, 2), format!("{two:?} (matches, boxes)"));
    engine.close(info.doc_id);

    println!("{}", if failures == 0 { "ALL PASSED".to_string() } else { format!("{failures} FAILED") });
    std::process::exit(failures);
}
