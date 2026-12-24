//! After a redaction: whether the words that were removed are still somewhere in the document. On other pages, or beside
//! the pages: hidden copies of text, bookmarks, the title, comments, form fields, links, names of attached files, scripts.
//! Only looked for and told; what's in pictures and inside attached files isn't seen.
use serde::{Deserialize, Serialize};

/// What to look for, from the text a redaction took out.
#[derive(Serialize, Default, Debug, PartialEq)]
pub struct Terms {
    pub words: Vec<String>,
    /// There were more than are looked for.
    pub more: bool,
}

/// One place beside the pages' text that still has a removed word.
#[derive(Serialize, Debug)]
pub struct Place {
    /// tag, bookmark, details, comment, field, link, file, script or other (see fo_pdf_elsewhere_json).
    pub kind: String,
    /// The page it belongs to, if it's known.
    pub page: Option<usize>,
    pub word: String,
    /// The text around it.
    pub text: String,
}

/// Where removed words still are.
#[derive(Serialize, Default, Debug)]
pub struct Leftovers {
    /// Pages whose text has them, with the words.
    pub pages: Vec<(usize, Vec<String>)>,
    pub places: Vec<Place>,
    /// Pages whose text couldn't be read.
    pub unread: Vec<usize>,
}

/// A text beside the pages, as fo_pdf_elsewhere_json gives it.
#[derive(Deserialize)]
pub struct Elsewhere {
    pub k: String,
    pub p: i64,
    pub t: String,
}

const MAX_TERMS: usize = 300;

/// Lower case, one space for any white space, no soft hyphens or marks without width; and for each letter where in the
/// text (in letters) it came from.
fn plain(s: &str) -> (Vec<char>, Vec<usize>) {
    let (mut out, mut at) = (Vec::with_capacity(s.len()), Vec::with_capacity(s.len()));
    for (i, c) in s.chars().enumerate() {
        match c {
            '\u{ad}' | '\u{200b}'..='\u{200f}' | '\u{202a}'..='\u{202e}' | '\u{2060}' | '\u{feff}' => {}
            '\u{fb00}'..='\u{fb04}' => {
                for l in ["ff", "fi", "fl", "ffi", "ffl"][c as usize - 0xfb00].chars() {
                    out.push(l);
                    at.push(i);
                }
            }
            c if c.is_whitespace() || c.is_control() => {
                if out.last().is_some_and(|&l| l != ' ') {
                    out.push(' ');
                    at.push(i);
                }
            }
            c => {
                for l in c.to_lowercase() {
                    out.push(l);
                    at.push(i);
                }
            }
        }
    }
    (out, at)
}

/// Letters that make one word together, side by side: digits, or letters of a script with capitals. (Others are often
/// written without spaces between words.)
fn joined(a: char, b: char) -> bool {
    let cased = |c: char| c.is_lowercase() || c.is_uppercase();
    (a.is_numeric() && b.is_numeric()) || (cased(a) && cased(b))
}

/// Where `term` (as `plain` gives it) is in `text`, not as a part of a longer word or number.
fn find(text: &[char], term: &[char]) -> Option<usize> {
    let n = term.len();
    if n == 0 || text.len() < n {
        return None;
    }
    (0..=text.len() - n).find(|&i| {
        text[i] == term[0]
            && text[i..i + n] == *term
            && (i == 0 || !joined(text[i - 1], text[i]))
            && (i + n == text.len() || !joined(text[i + n - 1], text[i + n]))
    })
}

/// The words and phrases to look for: each stretch of removed text as it was, and out of it what says something by itself
/// (numbers, addresses, names). Single common words out of a sentence would be found everywhere.
pub fn terms<'a>(removed: impl IntoIterator<Item = &'a str>) -> Terms {
    let mut out = Terms::default();
    let mut had = std::collections::HashSet::new();
    let mut add = |s: &str| {
        let s = s.trim_matches(|c: char| !c.is_alphanumeric()).split_whitespace().collect::<Vec<_>>().join(" ");
        let (key, _) = plain(&s);
        let letters = key.iter().filter(|c| c.is_alphanumeric()).count();
        // (Two letters of Chinese or Japanese are a word already, a name even.)
        let short = if key.iter().any(|&c| c >= '\u{2e80}') { 2 } else { 3 };
        if letters < short || !had.insert(key) {
            return;
        }
        if out.words.len() < MAX_TERMS {
            out.words.push(s);
        } else {
            out.more = true;
        }
    };
    let runs: Vec<&str> = removed.into_iter().flat_map(str::lines).filter(|l| !l.trim().is_empty()).collect();
    for run in &runs {
        add(run);
    }
    for run in &runs {
        let words: Vec<&str> = run.split_whitespace().collect();
        let capital = |w: &str| w.trim_start_matches(|c: char| !c.is_alphanumeric()).starts_with(char::is_uppercase);
        // (A name's parts by themselves; not "Page" out of "Page 1", which every page has.)
        let name = words.len() <= 3 && words.iter().all(|w| capital(w) && !w.contains(|c: char| c.is_numeric()));
        for w in &words {
            let digits = w.chars().filter(char::is_ascii_digit).count();
            if digits >= 4 || w.contains('@') || (name && w.chars().count() >= 4) {
                add(w);
            }
        }
        // Names in a sentence: capitals one after another.
        if words.len() > 3 {
            for names in words.split(|w| !capital(w)).filter(|g| g.len() > 1 && g.len() <= 4) {
                add(&names.join(" "));
            }
        }
    }
    out
}

/// Looks for the terms in texts.
pub struct Finder(Vec<(String, Vec<char>)>);

impl Finder {
    pub fn new(words: &[String]) -> Self {
        Finder(words.iter().map(|w| (w.clone(), plain(w).0)).filter(|(_, p)| !p.is_empty()).collect())
    }

    /// The words that are in `text`.
    pub fn in_text(&self, text: &str) -> Vec<String> {
        let (t, _) = plain(text);
        self.0.iter().filter(|(_, p)| find(&t, p).is_some()).map(|(w, _)| w.clone()).collect()
    }

    /// The first (longest told) word that's in `text`, with the text around it.
    pub fn place(&self, e: &Elsewhere) -> Option<Place> {
        let (t, at) = plain(&e.t);
        let (word, i, n) = self.0.iter().filter_map(|(w, p)| find(&t, p).map(|i| (w, i, p.len()))).max_by_key(|x| x.2)?;
        let all: Vec<char> = e.t.chars().collect();
        let (from, to) = (at[i], at[i + n - 1] + 1);
        let (a, b) = (from.saturating_sub(30), (to + 30).min(all.len()));
        let mut text = all[a..b].iter().collect::<String>().split_whitespace().collect::<Vec<_>>().join(" ");
        if a > 0 {
            text.insert(0, '…');
        }
        if b < all.len() {
            text.push('…');
        }
        Some(Place { kind: e.k.clone(), page: usize::try_from(e.p).ok(), word: word.clone(), text })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn terms_say_something_by_themselves() {
        let t = |s: &[&str]| terms(s.iter().copied()).words;
        assert_eq!(t(&["4417"]), ["4417"]);
        assert_eq!(t(&["John Smith"]), ["John Smith", "John", "Smith"]);
        // Out of a sentence only what stands out, not "the" and "paid".
        assert_eq!(
            t(&["the bank paid John Smith 12500 for it, see js@example.com."]),
            ["the bank paid John Smith 12500 for it, see js@example.com", "12500", "js@example.com", "John Smith"]
        );
        assert_eq!(t(&["Page 1.", "Paid in full"]), ["Page 1", "Paid in full"]);
        // Too short to mean anything, the same twice, and only signs.
        assert!(t(&["a", "42", "—", " "]).is_empty());
        assert_eq!(t(&["Total", "total."]), ["Total"]);
        assert_eq!(t(&["王伟"]), ["王伟"]);
        let many: Vec<String> = (0..400).map(|i| format!("{}", 100_000 + i)).collect();
        let r = terms(many.iter().map(String::as_str));
        assert!(r.words.len() == 300 && r.more);
    }

    #[test]
    fn found_as_words_not_inside_others() {
        let f = Finder::new(&["4417".into(), "John Smith".into(), "office".into(), "王伟".into()]);
        for (text, n) in [
            ("Account 4417 ok", 1), ("A-4417-B", 1), ("Account4417ok", 1), ("14417", 0), ("44170", 0),
            ("JOHN\n  smith", 1), ("John\u{a0}Smith", 1), ("John Smithson", 0), ("o\u{fb03}ce", 1), ("of\u{ad}fice", 1), ("报告王伟先生", 1), ("", 0),
        ] {
            assert_eq!(f.in_text(text).len(), n, "{text:?}");
        }
    }

    #[test]
    fn a_place_shows_the_text_around() {
        let f = Finder::new(&["Smith".into(), "John Smith".into()]);
        let e = |t: &str| Elsewhere { k: "bookmark".into(), p: -1, t: t.into() };
        let p = f.place(&e("Letter to John  Smith")).unwrap();
        assert_eq!((p.word.as_str(), p.text.as_str(), p.page), ("John Smith", "Letter to John Smith", None));
        let long = format!("{} SMITH {}", "İx ".repeat(40), "y ".repeat(40));
        let p = f.place(&e(&long)).unwrap();
        assert!(p.text.contains("SMITH") && p.text.starts_with('…') && p.text.ends_with('…'), "{}", p.text);
        assert!(f.place(&e("nobody")).is_none());
    }
}
