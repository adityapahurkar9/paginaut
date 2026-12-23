//! Digital signature check: cargo run --example dsc_test -- <file.pdf> <scratch-dir>
//! Signs with a throwaway in-memory certificate (nothing is added to your
//! certificate store), signs again as a second signer, checks both, then
//! checks that an edit after signing and a tampered byte are both caught.
use paginaut_lib::dsc;
use paginaut_lib::engine::{mupdf::{SignRequest, StampPart}, Engine, Protection, SaveOptions, StampPage};
use serde_json::Value;

fn check(engine: &Engine, path: &str) -> Vec<(Value, dsc::SigCheck)> {
    let info = engine.open(path).unwrap();
    let list: Vec<Value> = serde_json::from_str(&engine.sigs_json(info.doc_id).unwrap()).unwrap();
    let out = list
        .into_iter()
        .filter(|s| s["signed"] == true)
        .map(|s| {
            let i = s["i"].as_u64().unwrap() as usize;
            let (data, cms) = engine.sig_data(info.doc_id, i).unwrap();
            let v = dsc::verify(&data, &cms, None);
            (s, v)
        })
        .collect();
    engine.close(info.doc_id);
    out
}

fn text(t: &str, size: f32, width: f32, valign: u8, matrix: [f32; 6]) -> StampPart {
    StampPart {
        text: Some(t.into()),
        image: None,
        font: Some("sans-serif".into()),
        size,
        color: [0.2, 0.2, 0.2],
        bold: false,
        align: Some("center".into()),
        width,
        height: 0.0,
        valign,
        matrix,
        opacity: 1.0,
    }
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let dir = std::path::Path::new(&args[2]);
    std::fs::create_dir_all(dir).unwrap();
    let src = dir.join("dsc-src.pdf");
    std::fs::copy(&args[1], &src).unwrap();
    let engine = Engine::new(4, 64 << 20).unwrap();

    let req = |name: &str, rect: [f32; 4]| SignRequest {
        field: -1,
        rect,
        dn: [name.into(), "Paginaut test".into(), String::new(), String::new(), "IN".into()],
        reason: "I approve this document".into(),
        location: "Pune".into(),
        image: None,
        flags: 1 | 4 | 8 | 16, // labels, date, name, name as graphic
        lock: false,
        max: 16384,
    };

    // First signer, visible, into a new file.
    let signed1 = dir.join("dsc-signed-1.pdf").to_string_lossy().into_owned();
    let cert = dsc::test_cert("Paginaut Test Signer").unwrap();
    println!("cert: {:?}", cert.summary().name);
    let info = engine.open(src.to_str().unwrap()).unwrap();
    // As in the app: the undo journal is on.
    engine.doc(info.doc_id).unwrap().forms_init().unwrap();
    let t = std::time::Instant::now();
    engine
        .sign(info.doc_id, Some(signed1.clone()), 0, req("Paginaut Test Signer", [300.0, 700.0, 520.0, 760.0]), |data| cert.sign(data, 0))
        .unwrap();
    println!("signed 1 in {:?}", t.elapsed());
    engine.close(info.doc_id);
    for (s, v) in check(&engine, &signed1) {
        println!("after 1: {} page {} changed {} invalidAt {} | intact {} trust {} signer {:?} {}", s["name"], s["page"], s["changed"], s["invalidAt"], v.intact, v.trust, v.signer, v.detail);
    }

    // Second signer, invisible, in place on a copy.
    let signed2 = dir.join("dsc-signed-2.pdf").to_string_lossy().into_owned();
    std::fs::copy(&signed1, &signed2).unwrap();
    let cert2 = dsc::test_cert("Second Signer").unwrap();
    let info = engine.open(&signed2).unwrap();
    engine.sign(info.doc_id, None, 0, req("Second Signer", [0.0; 4]), |data| cert2.sign(data, 0)).unwrap();
    engine.close(info.doc_id);
    for (s, v) in check(&engine, &signed2) {
        println!("after 2: {} changed {} invalidAt {} | intact {} trust {} signer {:?}", s["name"], s["changed"], s["invalidAt"], v.intact, v.trust, v.signer);
    }

    // An annotation added after signing: the signatures still check out, and are marked changed.
    let edited = dir.join("dsc-edited.pdf").to_string_lossy().into_owned();
    std::fs::copy(&signed2, &edited).unwrap();
    let info = engine.open(&edited).unwrap();
    let d = engine.doc(info.doc_id).unwrap();
    d.forms_init().unwrap();
    let e = paginaut_lib::engine::mupdf::AnnotEdit { rect: Some([50.0, 50.0, 150.0, 90.0]), ..Default::default() };
    d.annot_edit(0, None, Some("Square"), e, false, "tester").unwrap();
    drop(d);
    engine.save(info.doc_id, (0..info.page_count).collect(), vec![0; info.page_count], None).unwrap();
    engine.close(info.doc_id);
    for (s, v) in check(&engine, &edited) {
        println!("after edit: {} changed {} invalidAt {} | intact {}", s["name"], s["changed"], s["invalidAt"], v.intact);
    }

    // What counts as the pages being changed after a signature: not a second signature or a comment (above), but new
    // content, a turned page, or another page.
    let pages = |path: &str| check(&engine, path).iter().map(|(s, _)| s["pages"].as_str().unwrap_or("?").to_string()).collect::<Vec<_>>();
    assert_eq!(pages(&signed1), ["same"], "just signed");
    assert_eq!(pages(&signed2), ["same", "same"], "a second signature");
    assert_eq!(pages(&edited), ["same", "same"], "a comment");
    // Signed without locking the form: a comment is allowed. With it, it isn't.
    let locks = |path: &str| check(&engine, path).iter().map(|(s, _)| s["lock"] == true).collect::<Vec<_>>();
    assert_eq!(locks(&edited), [false, false], "signed without a lock");
    let locked = dir.join("dsc-form-locked.pdf").to_string_lossy().into_owned();
    let info = engine.open(src.to_str().unwrap()).unwrap();
    engine.doc(info.doc_id).unwrap().forms_init().unwrap();
    engine.sign(info.doc_id, Some(locked.clone()), 0, SignRequest { lock: true, ..req("Paginaut Test Signer", [300.0, 700.0, 520.0, 760.0]) }, |data| cert.sign(data, 0)).unwrap();
    engine.close(info.doc_id);
    assert_eq!(locks(&locked), [true], "signed with a lock");
    let after = |name: &str, change: &dyn Fn(&paginaut_lib::engine::Doc), order: Vec<usize>, rot: Vec<i32>| {
        let p = dir.join(format!("dsc-pages-{name}.pdf")).to_string_lossy().into_owned();
        std::fs::copy(&signed2, &p).unwrap();
        let info = engine.open(&p).unwrap();
        let d = engine.doc(info.doc_id).unwrap();
        d.forms_init().unwrap();
        change(&d);
        drop(d);
        let saved = engine.save(info.doc_id, order, rot, None).unwrap();
        engine.close(saved.doc_id);
        pages(&p)
    };
    let n = {
        let i = engine.open(&signed2).unwrap();
        engine.close(i.doc_id);
        i.page_count
    };
    let all: Vec<usize> = (0..n).collect();
    let mut turned = vec![0; n];
    turned[0] = 90;
    assert_eq!(after("turned", &|_| (), all.clone(), turned), ["changed", "changed"], "a page turned");
    if n > 1 {
        // The last one: the signatures are on the first, and go with it.
        assert_eq!(after("deleted", &|_| (), (0..n - 1).collect(), vec![0; n]), ["changed", "changed"], "a page deleted");
    }
    let stamp = |d: &paginaut_lib::engine::Doc| {
        d.stamp_pages(&[StampPage { page: 0, parts: vec![text("Stamped", 12.0, 200.0, 0, [1.0, 0.0, 0.0, 1.0, 36.0, 36.0])] }], "Header", false, true).unwrap();
    };
    let fill = |d: &paginaut_lib::engine::Doc| {
        for w in serde_json::from_str::<Vec<Value>>(&d.widgets_json(0).unwrap()).unwrap() {
            let num = w["n"].as_i64().unwrap() as i32;
            match w["t"].as_str() {
                Some("text") => drop(d.widget_set(0, num, "7")),
                Some("checkbox") => drop(d.widget_toggle(0, num)),
                _ => {}
            }
        }
    };
    assert_eq!(after("filled", &fill, all.clone(), vec![0; n]), ["same", "same"], "a form filled in (where there is one)");
    assert_eq!(after("stamped", &stamp, all.clone(), vec![0; n]), ["changed", "changed"], "text put on a page");

    // The same with a file that needs a password: both versions are read with its key.
    let locked = dir.join("dsc-locked.pdf").to_string_lossy().into_owned();
    std::fs::copy(&src, &locked).unwrap();
    let info = engine.open(&locked).unwrap();
    let protect = Some(Protection { remove: false, user: "open1".into(), owner: "own1".into(), perms: -1 });
    let saved = engine.save_with(info.doc_id, all.clone(), vec![0; n], None, SaveOptions { protect, ..Default::default() }).unwrap();
    engine.close(saved.doc_id);
    let unlock = || {
        let i = engine.open(&locked).unwrap();
        engine.unlock(i.doc_id, "open1").unwrap().expect("unlocks")
    };
    let pages_locked = || {
        let i = unlock();
        let list: Vec<Value> = serde_json::from_str(&engine.sigs_json(i.doc_id).unwrap()).unwrap();
        engine.close(i.doc_id);
        list.iter().filter(|s| s["signed"] == true).map(|s| s["pages"].as_str().unwrap_or("?").to_string()).collect::<Vec<_>>()
    };
    let info = unlock();
    engine.sign(info.doc_id, None, 0, req("Paginaut Test Signer", [0.0; 4]), |data| cert.sign(data, 0)).unwrap();
    engine.close(info.doc_id);
    for (name, want) in [("filled", "same"), ("stamped", "changed")] {
        let info = unlock();
        let d = engine.doc(info.doc_id).unwrap();
        d.forms_init().unwrap();
        if name == "filled" {
            let e = paginaut_lib::engine::mupdf::AnnotEdit { rect: Some([50.0, 50.0, 150.0, 90.0]), ..Default::default() };
            d.annot_edit(0, None, Some("Square"), e, false, "tester").unwrap();
            fill(&d);
        } else {
            stamp(&d);
        }
        drop(d);
        let saved = engine.save(info.doc_id, all.clone(), vec![0; n], None).unwrap();
        engine.close(saved.doc_id);
        assert_eq!(pages_locked(), [want], "with a password: {name}");
    }
    let t = std::time::Instant::now();
    let info = engine.open(dir.join("dsc-pages-stamped.pdf").to_str().unwrap()).unwrap();
    engine.sigs_json(info.doc_id).unwrap();
    engine.close(info.doc_id);
    println!("opened and compared in {:?}", t.elapsed());
    println!("pages changed after a signature: told apart ({n} pages)");

    // A changed byte inside the signed part: caught.
    let mut bytes = std::fs::read(&signed1).unwrap();
    let pos = bytes.windows(12).position(|w| w == b"Paginaut tes").unwrap_or(200);
    bytes[pos] ^= 0x20;
    let tampered = dir.join("dsc-tampered.pdf").to_string_lossy().into_owned();
    std::fs::write(&tampered, bytes).unwrap();
    for (s, v) in check(&engine, &tampered) {
        println!("tampered: {} | intact {} trust {} {}", s["name"], v.intact, v.trust, v.detail);
    }

    // Signing in place that fails (a cancelled PIN, no timestamp): the file is exactly as it was; then it works.
    let inplace = dir.join("dsc-inplace.pdf").to_string_lossy().into_owned();
    std::fs::copy(&src, &inplace).unwrap();
    let before = std::fs::read(&inplace).unwrap();
    let info = engine.open(&inplace).unwrap();
    let r = engine.sign(info.doc_id, None, 0, req("Cancelled", [0.0; 4]), |_| Err("Signing was cancelled.".into()));
    let after = std::fs::read(&inplace).unwrap();
    println!("in place, failed: {:?} | file unchanged {} | no temporary left {}", r.err(), before == after, !std::path::Path::new(&format!("{inplace}.signing.tmp")).exists());
    engine.sign(info.doc_id, None, 0, req("Paginaut Test Signer", [0.0; 4]), |data| cert.sign(data, 0)).unwrap();
    engine.close(info.doc_id);
    let sigs = check(&engine, &inplace);
    println!("in place, then signed: {} signature(s), all intact {}", sigs.len(), sigs.iter().all(|(_, v)| v.intact));

    // Signing into a new file whose name is taken, failing: the file that was there stays as it was.
    let taken = dir.join("dsc-taken.pdf").to_string_lossy().into_owned();
    std::fs::write(&taken, b"someone else's file").unwrap();
    let info = engine.open(src.to_str().unwrap()).unwrap();
    let r = engine.sign(info.doc_id, Some(taken.clone()), 0, req("Cancelled", [0.0; 4]), |_| Err("Signing was cancelled.".into()));
    let kept = std::fs::read(&taken).unwrap() == b"someone else's file";
    println!("new file, failed: {:?} | the file there is kept {} | no temporary left {}", r.err(), kept, !std::path::Path::new(&format!("{taken}.signing.tmp")).exists());
    assert!(kept, "a failed signing took away the file at the new name");
    engine.sign(info.doc_id, Some(taken.clone()), 0, req("Paginaut Test Signer", [0.0; 4]), |data| cert.sign(data, 0)).unwrap();
    engine.close(info.doc_id);
    let sigs = check(&engine, &taken);
    println!("new file, then signed: {} signature(s), all intact {}", sigs.len(), sigs.iter().all(|(_, v)| v.intact));

    // A certificate file (PAGINAUT_TEST_PFX, password in PAGINAUT_TEST_PFX_PW), and a trusted timestamp from the
    // service in PAGINAUT_TEST_TSA (needs internet). Both optional.
    let pfx = std::env::var("PAGINAUT_TEST_PFX").ok();
    let tsa = std::env::var("PAGINAUT_TEST_TSA").ok();
    if pfx.is_none() && tsa.is_none() {
        return;
    }
    let file_cert = match &pfx {
        Some(p) => {
            let wrong = dsc::Cert::from_pfx(p, "not the password").err();
            println!("pfx, wrong password: {wrong:?}");
            dsc::Cert::from_pfx(p, &std::env::var("PAGINAUT_TEST_PFX_PW").unwrap_or_default()).unwrap()
        }
        None => dsc::test_cert("Timestamp Signer").unwrap(),
    };
    println!("signer: {:?}", file_cert.summary().name);
    let stamped = dir.join("dsc-timestamped.pdf").to_string_lossy().into_owned();
    let info = engine.open(src.to_str().unwrap()).unwrap();
    engine.doc(info.doc_id).unwrap().forms_init().unwrap();
    let mut r = req("File Signer", [0.0; 4]);
    r.max = 40 * 1024;
    let t = std::time::Instant::now();
    engine
        .sign(info.doc_id, Some(stamped.clone()), 0, r, |data| {
            let cms = file_cert.sign(data, 0)?;
            match &tsa {
                Some(url) => dsc::add_timestamp(&cms, url).map(|(c, when)| {
                    println!("timestamp from {url}: {when} ({} bytes of signature)", c.len());
                    c
                }),
                None => Ok(cms),
            }
        })
        .unwrap();
    println!("signed in {:?}", t.elapsed());
    engine.close(info.doc_id);
    let mut signed_i = 0;
    for (s, v) in check(&engine, &stamped) {
        signed_i = s["i"].as_u64().unwrap() as usize;
        println!("file/timestamp: {} | intact {} trust {} signer {:?} | timestamp {} by {:?} trusted {} | {}", s["name"], v.intact, v.trust, v.signer, v.timestamp, v.tsa, v.timestamp_trusted, v.detail);
    }
    let info = engine.open(&stamped).unwrap();
    let (_, cms) = engine.sig_data(info.doc_id, signed_i).unwrap();
    engine.close(info.doc_id);
    let rv = dsc::revocation(&cms);
    println!("revocation: {} ({})", rv.status, rv.detail);
}
