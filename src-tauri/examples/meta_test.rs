//! Bookmarks, page labels, properties: cargo run --release --example meta_test -- <testfiles dir> <temp dir>
//! Works on copies; never touches the originals.
use paginaut_lib::engine::mupdf::{LabelRange, OutlineNode};
use paginaut_lib::engine::{Engine, Properties};

fn node(t: &str, p: i32, k: Vec<OutlineNode>) -> OutlineNode {
    OutlineNode { t: t.into(), p, y: 0.0, k }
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

    // Bookmarks.
    let tree = vec![node("Part one", 0, vec![node("Chapter 1", 1, vec![]), node("Chapter 2", 9, vec![])]), node("Part two", 500, vec![]), node("मराठी", 999, vec![])];
    d.set_outline(&tree).unwrap();
    let out = d.outline_json().unwrap();
    check("bookmarks written", out.contains("\"Chapter 2\",\"p\":9") && out.contains("\"Part two\",\"p\":500") && out.contains("मराठी"), out.chars().take(220).collect());
    d.undo(false).unwrap();
    check("undo bookmarks", d.outline_json().unwrap() == "[]", String::new());
    d.undo(true).unwrap();

    // Page labels.
    let ranges = vec![
        LabelRange { s: 0, st: "r".into(), p: String::new(), n: 1 },
        LabelRange { s: 4, st: "D".into(), p: String::new(), n: 1 },
        LabelRange { s: 990, st: "D".into(), p: "A-".into(), n: 1 },
    ];
    d.set_page_labels(&ranges).unwrap();
    let labels = engine.page_labels(info.doc_id).unwrap().unwrap_or_default();
    check("page labels", labels.get(0).map(String::as_str) == Some("i") && labels.get(4).map(String::as_str) == Some("1") && labels.get(991).map(String::as_str) == Some("A-2"), format!("{:?} … {:?}", &labels[..6.min(labels.len())], labels.get(991)));
    let back = d.page_label_ranges().unwrap();
    check("label ranges read back", back.len() == 3 && back[2].p == "A-" && back[1].st == "D", String::new());

    // Properties: an empty title on a file with no Info dictionary yet is fine.
    let blank = d.set_properties(&Properties { author: "x".into(), ..Default::default() });
    check("empty title, no Info yet", blank.is_ok() && d.properties().author == "x", format!("{:?}", blank.err()));
    // Properties.
    d.set_properties(&Properties { title: "Test title".into(), author: "आदित्य".into(), subject: "S".into(), keywords: "a, b".into(), ..Default::default() }).unwrap();
    let pr = d.properties();
    check("properties", pr.title == "Test title" && pr.author == "आदित्य" && pr.keywords == "a, b", format!("{} / {}", pr.title, pr.author));

    // All of it survives saving (in place) and reopening.
    let n = info.page_count;
    let saved = engine.save(info.doc_id, (0..n).collect(), vec![0; n], None).unwrap();
    let d = engine.doc(saved.doc_id).unwrap();
    let out = d.outline_json().unwrap();
    let labels = engine.page_labels(saved.doc_id).unwrap().unwrap_or_default();
    check("after reopening", out.contains("Chapter 2") && labels.get(2).map(String::as_str) == Some("iii") && d.properties().author == "आदित्य" && saved.title == "Test title", String::new());
    // Labels worked out from the ranges (no page loaded) match MuPDF's own, page by page; here and in the test files.
    let same = |id: u64| {
        let d = engine.doc(id).unwrap();
        let ours = engine.page_labels(id).unwrap();
        let theirs: Vec<String> = (0..d.page_count()).map(|i| d.label(i).unwrap()).collect();
        let plain = theirs.iter().enumerate().all(|(i, l)| l.is_empty() || *l == (i + 1).to_string());
        match ours {
            Some(o) => o == theirs,
            None => plain,
        }
    };
    check("labels as MuPDF gives them", same(saved.doc_id), String::new());
    engine.close(saved.doc_id);
    for f in ["labelled.pdf", "labels.pdf", "text-1000.pdf"] {
        let i = engine.open(&format!("{dir}/{f}")).unwrap();
        check(&format!("labels as MuPDF gives them: {f}"), same(i.doc_id), String::new());
        engine.close(i.doc_id);
    }

    // Two reports in one file, each numbered from 1 in the same style: still two after a page is deleted (the
    // second used to run on from the first).
    let two = format!("{tmp}/two-reports.pdf");
    std::fs::copy(format!("{dir}/text-1000.pdf"), &two).unwrap();
    let i = engine.open(&two).unwrap();
    let d = engine.doc(i.doc_id).unwrap();
    d.forms_init().unwrap();
    d.set_page_labels(&[LabelRange { s: 0, st: "D".into(), p: String::new(), n: 1 }, LabelRange { s: 10, st: "D".into(), p: String::new(), n: 1 }]).unwrap();
    drop(d);
    let n = i.page_count;
    let saved = engine.save(i.doc_id, (0..n).filter(|&p| p != 3).collect(), vec![0; n], None).unwrap();
    let labels = engine.page_labels(saved.doc_id).unwrap().unwrap_or_default();
    let at = |k: usize| labels.get(k).cloned().unwrap_or_default();
    check("two reports stay two after a page is deleted", at(8) == "9" && at(9) == "1" && at(10) == "2", format!("{:?}", &labels[..12.min(labels.len())]));
    engine.close(saved.doc_id);

    // Pages moved between parts numbered apart (i ii iii, 1 to 7): the part a page is moved into carries on after it.
    let moved = |name: &str, first: Vec<usize>| {
        let p = format!("{tmp}/moved-{name}.pdf");
        std::fs::copy(format!("{dir}/text-1000.pdf"), &p).unwrap();
        let i = engine.open(&p).unwrap();
        let d = engine.doc(i.doc_id).unwrap();
        d.forms_init().unwrap();
        d.set_page_labels(&[LabelRange { s: 0, st: "r".into(), p: String::new(), n: 1 }, LabelRange { s: 3, st: "D".into(), p: String::new(), n: 1 }]).unwrap();
        drop(d);
        let saved = engine.save(i.doc_id, first, vec![0; i.page_count], None).unwrap();
        let l = engine.page_labels(saved.doc_id).unwrap().unwrap_or_default().join(" ");
        engine.close(saved.doc_id);
        l
    };
    for (name, order, want) in [
        ("into-body", vec![0, 2, 3, 4, 5, 1, 6, 7, 8, 9], "i ii 1 2 3 iii 4 5 6 7"),
        ("to-front", vec![9, 0, 1, 2, 3, 4, 5, 6, 7, 8], "7 i ii iii 1 2 3 4 5 6"),
        ("starts-later", vec![5, 6, 1, 7, 8], "3 4 i 5 6"),
        ("into-front", vec![0, 5, 1, 2, 3, 4, 6], "i 1 ii iii 2 3 4"),
    ] {
        let got = moved(name, order);
        check(&format!("labels, page moved {name}"), got == want, got);
    }

    println!("{}", if failures == 0 { "ALL PASSED".to_string() } else { format!("{failures} FAILED") });
    std::process::exit(failures);
}
