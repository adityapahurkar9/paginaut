# Paginaut bugs

Open bugs, newest first. Features and plans stay in ROADMAP.md; a fixed bug is ticked here and its fix is noted under
the release that carries it in ROADMAP.md.

From 0.9.13 and Android 0.6.8, a report from someone else can come with the app's error log and their system details
(desktop: Settings › About › Report a problem; Android: Settings › Report a problem), often as a GitHub issue
from the "Report a problem" form (labels bug and from-app), with only the parts the user chose to include. The log's paths and document names are already replaced with `<file>.ext`; its kinds are `panic`,
`start` (the last session ended without closing), `engine` (Android's engine process), `android` (a Kotlin crash),
`script` and `promise` (the page), and `failed` (a command the user saw fail). See ROADMAP.md, "Error logs".

## Open

### Windows (reported 2026-12-28)

- [x] "Save changes to …?": a long file name without spaces (words joined by _ and -) runs out over the dialog's right
      edge instead of wrapping inside it. Seen on closing a file after OCR. The title has no rule to break long words;
      Android's dialog title has none either, though its text does (src/styles.css, .dialog h2; src/mobile/mobile.css,
      .dialog h3; the title is made in src/store.ts, closeTab)
      Fixed in 0.9.22: long words break inside every dialog, its title and its text (Android: in the source, goes out
      with its next version)

### Fourth review: the fixes in the sections below (2026-12-23; fixed the same day; in 0.9.20 and Android 0.6.11)

- [x] A text box opened while the file is saved lands on the wrong page when that save removes or moves pages; an
      existing comment being edited likewise. Seen in the app: typed on "Page 2.", written on "Page 3."
      (src/pages.ts, adoptSaved: a draft's page isn't carried over to the new order)
      Fixed: what's typed during a save waits until the file is written, moves along with its page, and goes in then; a
      comment is found again by its place and text. A box still being typed in stays open (drafts.ts, hold and moved;
      annots.ts, draftbox.ts; unit-test.mjs, app-test.mjs)
- [x] Text in a form field is wiped when the field is left while the file is saved; only a passing message. Seen in the
      app (src/forms.ts, setNow)
      Fixed: it stays in the field and goes into the form after the save; the caret stays in the field too (forms.ts,
      setLater, keepTyped; app-test.mjs)
- [x] Split into files: the answer to "replace these?" still counts after pages change, and other files get replaced
      without being asked about (src/ui/PagesUI.tsx, SplitDialogInner)
      Fixed: every existing file is looked up at each click, and one that wasn't named yet is asked about first
      (names.ts, notAsked; unit-test.mjs, app-test.mjs)
- [x] OCR: a large word in the middle of a row of small ones is read before or after the whole row ("99 Only per month").
      Seen by running xy_order (engine/ocr.rs)
      Fixed: a tall piece is set aside only when the rest really are lines above each other (unit test in ocr.rs)
- [x] Redact says "Nothing found." without saying that some pages couldn't be searched, or that it stopped at the limit
      (src/ui/RedactPane.tsx)
      Fixed: both are said with nothing found too, as a warning (hits.ts, foundText; unit-test.mjs)
- [x] Edit text doesn't ask again after the file is signed again in the same tab (src/textedit.ts, mayChange)
      Fixed: the answer counts for the signatures the file had then; a new one is asked about (sigtext.ts, asksFor;
      unit-test.mjs, app-test.mjs)
- [x] Edit text doesn't ask while the signatures are still being checked, or when the check fails (src/textedit.ts)
      Fixed: it waits for the check, and asks when the check fails (dsc.ts, signaturesOf; app-test.mjs)
- [x] Android: sharing a second outside file takes away the first one's copy, or puts another file of the same name in its
      place, before the other app has read it (PaginautPlugin.kt, share). Not tried on a phone
      Fixed: each share has a folder of its own, removed after a day. Tried on the Android 7 emulator (0.6.11): two files
      called scan.pdf shared one after the other each keep their own copy, and both are gone two days later
- [x] Older: a file replaced by a save or export gets its folder's permissions, not its own (engine/mod.rs, write_beside)
      Fixed: the new file has the old one's permissions from before anything is written into it, and a link stays a link
      (engine/mod.rs, same_permissions, take_place; unit test there)

Run after these fixes: Windows: Rust unit tests 75, unit-test.mjs 34, cli-test.mjs 11, every engine suite, app-test.mjs 60.
Linux (WSL): Rust unit tests 75, the sigpages, edit, select, redact and insert suites, cli-test.mjs 11. Android: the Kotlin
code compiles; the sharing fix was tried on an emulator, the rest not run there.

### Found while trying the fixes below in the app (2026-12-23; fixed the same day; in 0.9.20 and Android 0.6.11)

- [x] After an undo, what's added next can be broken, and is saved that way. Edit text, Ctrl+Z, edit again: "3. Read b" is
      drawn as "3 F B E  C" and can't be read back. A picture added again after its undo leaves an empty space, and the
      text of a comment (tried with Hindi and Russian letters in it) comes out as other letters. Undo takes the font or
      picture out of the document, but MuPDF goes on remembering that it was added (doc->resources), so the next edit
      points at something that isn't there. In 0.9.19, and likely in every release with these tools. Seen in the engine
      (outline-links.pdf), not yet tried in the app. (src-tauri/native/paginaut.c, fo_pdf_undo; MuPDF's pdf-resources.c)
      Fixed: what undo takes out of the document is forgotten there too, so the next edit adds its font or picture
      afresh (paginaut.c, forget_gone, abandon_step; edit_test)
- [x] Edit text: a word longer than its paragraph was wide was cut off, without a message. The heading "Introduction"
      changed to "IntroductionFIRST" (outline-links.pdf) was saved as "IntroductionF".
      Fixed: it's drawn past the old edge (MuPDF clipped the text to its box), moved sideways if it would leave the page,
      and refused with a message, the text kept in its box, when a word is wider than the page. Text that wraps can still
      lie over what's below the paragraph, as before (paginaut.c, fo_edit_text, keep_on_page; edit_test)
- [x] A PDF signed with Paginaut showed "At least one signature is invalid" as soon as a comment, or a second signature, was
      added to it, though the signature allows that. Since 0.9.12. MuPDF notes "locks these fields:" with an empty list in
      every signature it makes, and that was taken for a lock.
      Fixed: only that empty list counts as no lock; a lock that names fields, or that can't be made out, still does
      (paginaut.c, locks_fields; sigpages_test and dsc_test). A signature that locks the form still turns invalid

- [x] An e-book made from a PDF (pdf2htmlEX) now and then opened in its plain form instead of with its pages drawn as they
      are; about 1 time in 15 when the computer is busy. Windows (a virus scan, the search index) had the new file
      open just when it was renamed. In every release with these. The same could fail an Office conversion, a download, or saving the settings.
      Fixed: tried again for up to three seconds wherever a new file is renamed (engine/mod.rs, rename_new). Run: 3 of 40
      failed before, none of 40 after
- [x] The PDF/A check could read the type of a property in the file's metadata wrong ("open choice of …"), by how the
      compiler orders a call's arguments. Seen as a warning when compiling for Android; no wrong result was seen
      (paginaut.c, pa_norm_type)

After the fixes in this section and the Codex ones: unit tests on Windows (73) and Linux, the page's (28), cli-test
(11, both systems), all engine suites on Windows, five of them on Linux, and tools/app-test.mjs in the built app on Windows. For
Android the engine compiles and the page builds; the Kotlin isn't compiled and nothing was run on a phone.

### Third review: the fixes in the next section (2026-12-23; fixed the same day; in 0.9.20 and Android 0.6.11)

Done another way than the rounds before, which each closed the case found and left its neighbours: a test that fails
first, then a rule that covers the kind. The check after a signature lists what may differ and warns for the rest; typed
text belongs to its tab, not to the box on the page.

After these: the unit tests pass on Windows (65) and Linux (66), and the page's own twelve; so do the eleven engine suites,
pdfa_keep_test and dsc_test (five files) on Windows, and sigpages_test and edit_test on Linux (dsc_test is for Windows).
The typed text and the signature bar were tried in the built app on Windows only. For Android, the engine was checked to
compile and the page to build; nothing was run there.

The check for pages changed after a signature (paginaut.c; about 30 more files in sigpages_test, 16 failed before)

- [x] It could still be got around: a page's /Parent pointed elsewhere; a page with /Kids; a branch's /Count; a drawing
      also listed as a page; a font added for a drawing, pattern or Type 3 letter to pick up; other encryption settings; an
      object that sets off a repair once the page is shown; a colour profile added to the document.
      Fixed: "same" is only said for a file that reads one way: a page tree as it should be, the same protection, nothing
      that sets off a repair, and a list of the entries that may change (catalog_may_change, page_not_drawn)
- [x] A drawing with over 1000 layers always got a warning. The pages are walked first, which sets the limit
- [x] A change was missed when MuPDF's own check gave up. Whether anything was added is now told from the file's length
- [x] Details and the bar said what the pages show was unaltered, though comments and form entries aren't compared. They
      now say it's the pages' own content, and that a comment can cover what's on a page (src/sigtext.ts)

Typed text (src/drafts.ts, src/draftbox.ts; tools/app-test.mjs runs these in the app, tools/unit-test.mjs the rules)

- [x] Text that couldn't be put into the page was lost, or could be written in the wrong place: when a second paragraph was
      opened, its page scrolled away, the tab moved to another window, or a close was cancelled at the second question.
      Fixed: the tab keeps it. The box comes back with its page, a paragraph is found again before it's written, and a tab
      with such text doesn't move
- [x] Words typed in a text box while it was being written were lost. It takes none until that's done
- [x] Save stopped without saying the file wasn't saved, also for an edit in another tab. It says so and why, and only its
      own tab counts
- [x] Saving rotations by itself closed a paragraph being typed. It waits

Exporting a picture over an existing file (src-tauri/src/convert.rs)

- [x] On Windows the file lost its own permissions and took the folder's. Windows' own ReplaceFile keeps them
- [x] It failed on drives that can't flush a file, though the picture was written. Only real errors of the drive count

### Review of the fixes below (2026-12-23; fixed the same day; in 0.9.20 and Android 0.6.11)

The fixes in the next section, reviewed in turn. After these: the unit tests pass on Windows and Linux (65 each), as do
the eleven engine suites, dsc_test (five files), pdfa_keep_test and, on both systems, sigpages_test. The signature bar,
Save and closing were tried in the built app on Windows. MuPDF is patched (build-mupdf.ps1) and its libraries rebuilt
for Windows, Linux and Android. The Ubuntu 22.04 copy that Linux releases are made from still has the old one:
linux.sh release now rebuilds it when MuPDF's source is newer (that step hasn't been run yet).

The check for pages changed after a signature

- [x] It could be got around in nine ways, each leaving a green signature over changed pages, or the app hanging: a page
      tree that loops; content that calls itself /Type /Annot; objects pointed back at older bytes; objects supplied
      after signing; resources named P, Parent or Metadata; deep nesting; bytes before the header; an unreadable object;
      layers switched. And a font added to the form's shared list warned for nothing.
      Fixed: replaced. The file as signed and as it is now are opened as two documents and what their pages draw with is
      compared; "same" needs everything read and equal, and what can't be read is "unknown", which is a warning
      (paginaut.c, pages_since). sigpages_test has 47 files made for this, and is in the test gate
- [x] MuPDF, judging the changes after a signature, wrote outside its table when the file refers to an object number it
      doesn't have: a signed file could crash Paginaut (seen on Linux) or damage its memory. In every release so far.
      Found by sigpages_test. Fixed in MuPDF (pdf-xref.c, mark_change; patched by build-mupdf.ps1)
- [x] A document certified with forms and comments allowed only warned when its pages were changed. Now "not valid"
- [x] The bar left out that a signer couldn't be confirmed when the pages had changed as well. It says both

Other

- [x] Ctrl+S said "Saved" when a paragraph just typed couldn't be put into the page, and the text was gone.
      Fixed: Save stops, the message stays, and the paragraph (or text box) stays open with its text; closing asks first.
      Run, with the edit made to fail
- [x] Exporting a picture over an existing file: replaced a read-only file and a link on Linux, failed where the folder
      takes no new files or the name is very long, and could still destroy the old picture if the last resort failed.
      Fixed: replace_file (src-tauri/src/convert.rs), with tests for each but the last
- [x] Page numbers in capital Roman numerals at the top of a page stayed in the text (Word, Markdown, Read and Book).
      Fixed: left out when a page one or two away is numbered on from them; a chapter's "I" is kept

### Review of the fixes to the 2026-11-13 code review (2026-12-23; fixed the same day; in 0.9.20 and Android 0.6.11)

A second pass over the six commits that fixed the whole-codebase review below (e24bcc7, fcc5f5b, 392512d, 766a1c8,
89f288b, 367b3fb), looking for bugs in the fixes themselves. Each was checked against the code as it is at 0.9.19;
the ones marked "Run" were also seen happening with the built app, the rest are read from the code.
After the fixes: the unit tests pass on Windows (63) and Linux (64, tokens included), as do the ten engine suites and
dsc_test. The update, Compare, voice and Android fixes are only type-checked or compiled: not tried in the app.

Broken by a fix

- [x] A failed picture export deletes the file that was there: Codex 06 (below) came in with lot 2 (fcc5f5b), whose
      clean-up of a stopped export puts the chosen name on the list of files to remove before it's written. Run: one
      page to an existing read-only PNG says "Access is denied", and the PNG is gone. (src-tauri/src/convert.rs)
      Fixed: the picture is written under a temporary name and put in place when it's whole; only a file this run
      made is cleaned up (replace_file). Run: the read-only PNG is kept
- [x] Moving a page into another numbered part of a document numbers the pages after it from 1 again. Run: i, ii, iii,
      1 to 7 with page ii moved after page 3 gives i, ii, 1, 2, 3, i, 1, 2, 3, 4 (the last four were 4 to 7). Since lot 5
      (766a1c8) a range starts at its first number each time it's entered; before, the page kept its own number. Only
      the first time a range is met should start it; coming back to it should carry on from its last page.
      (native/paginaut.c, write_labels; meta_test covers a deletion only)
      Fixed: a range come back to carries on after its last page. A page moved in among others still takes a number
      of its own range. meta_test moves pages four ways
- [x] Compare: the kind the list is narrowed to stays for the next comparison (it was the list's own, and is now one
      for the app). If that comparison has differences of one other kind only, the list is empty, and the buttons
      that would show them aren't there. (src/ui/CompareUI.tsx, compareKind) Back to "all" when a comparison starts
      Fixed: a kind the comparison doesn't have counts as "all" (shownKind)
- [x] Update: once an installer is downloaded and not started (unsaved changes), it's used for every later Install in
      that run of the app, also when a check since then found a newer version: the older one is installed.
      (src-tauri/src/desk.rs, UPDATE_READY, update_install) Keep its version and compare
      Fixed: the installer is kept with its version and used again only for that one

Fixed only in part

- [x] Linux: a signature made with a certificate that had already expired, with a trusted timestamp, shows as valid.
      The check at the timestamp's time fails with "expired", and that is passed on as "expired" ("valid when it
      signed, expired since"), which a trusted timestamp turns green. Windows says "invalid: the certificate had
      expired when it signed". (src-tauri/src/dsc.rs, the Linux verify, Err "expired"; src/dsc.ts, verdictOf)
      Fixed: expired at the time it signed is "invalid" there too (dsc.rs, expired; checked in linux_tests)
- [x] Linux: updating can still throw away unsaved changes. They're looked for before the installer starts, but
      apt and its password prompt then run while Paginaut can be used, and it quits when they finish without looking
      again. Install can also be clicked a second time meanwhile. (src-tauri/src/desk.rs, update_run; src/update.ts,
      installUpdate)
      Fixed: Paginaut no longer quits by itself: it says the new version is installed, with Restart Paginaut, which
      looks for unsaved changes in every window first. Install can't be clicked again while it runs
- [x] Ctrl+S does nothing while a paragraph is being edited (Edit text): its editor keeps every key to itself. Its
      change also isn't among those Save waits for, so Save from the command palette, or closing the tab, right after
      typing can run before the change has arrived. The fix covered form fields and text boxes only; Codex 02 is the
      same gap on closing. (src/textedit.ts, the keydown and commit; src/store.ts, settleEdits, trackEdit)
      Fixed: Ctrl+S goes through, Save and closing take the paragraph in and wait for it, and closing a tab or the
      window first takes in whatever is being typed (settleToClose). Run: all of these, in a paragraph and a form field
- [x] A chapter heading that is only "I", "V" or "II" at the top of a page is still left out as a page number when
      saving as Word or Markdown and in Read and Book modes. Read and Book also no longer take "Page iv of 12" for
      one. (src-tauri/src/engine/mod.rs, roman_folio; src/reflow/model.ts, isPageNumber)
      Fixed: a capital numeral alone at the top of a page is kept; "Page iv of 12" is a page number again
- [x] Remove recognized text, after a redaction or text edit wrote the layer into the page, takes out all invisible
      text on that page: also a text layer the scan came with, which Paginaut didn't make. (native/paginaut.c,
      fo_ocr_apply, PaginautOCRMerged)
      Fixed: only invisible text in Paginaut's own OCR font is taken out. redact_test has a page with both

Small

- [x] Downloading a voice that's already downloading is refused, but takes the running download's stop switch with
      it, so Stop no longer works. Fixed for OCR languages and LibreOffice, not here; the page itself doesn't offer
      it, so it takes two windows. (src-tauri/src/desk.rs, piper_download)
      Fixed: a refused download leaves the running one's stop switch alone
- [x] Android: coming back to Paginaut while a file is opening can take the "Opening…" notice away early: the check for
      a sent file clears it even when it didn't put it there (since 367b3fb). (src/mobile/open.ts, checkIntent)
      Fixed: it clears only a notice it put up itself

Decided: a warning

- [x] An ordinary signature stays green, "the document hasn't been altered since it was signed", when page content was
      changed and saved after it; a later sentence says changes were saved. Chosen in lot 2, as such a signature
      forbids nothing, but Paginaut knows when the changes are more than forms and signing (invalidAt) and could show
      a warning. (src/dsc.ts, laterChange, describe)
      Fixed: a warning, "The document was changed after signing", when the pages themselves changed: added, removed,
      moved, turned or cropped, or their content (paginaut.c, pages_changed_since, "pages"). Not by invalidAt: that
      also counts a second signature and comments, which stay green. dsc_test covers each

Found while fixing these

- [x] Edit text on a signed file breaks its signatures outright, with no word beforehand: MuPDF won't add to a file
      after text was taken out, so Save writes it afresh and the signed bytes are gone (they then show as invalid).
      Redact warns of this; Edit text doesn't. The code's own note that a signed file is only ever added to isn't true
      here. (src/textedit.ts; src-tauri/src/engine/mod.rs, save_with, afresh)
      Fixed: Edit text and Add picture ask first, once per document: "Change a signed file?" (src/textedit.ts,
      mayChange; app-test). Tried in the app
- [x] A PDF of more than about 200 MB can't be signed: "compression bomb detected". The file is read whole with a guard
      meant for packed data. Run: dsc_test on scan-300.pdf (254 MB). (native/paginaut.c, signer_digest, fz_read_all)
      Fixed: the file is read in pieces, with no such guard (signer_digest). Run: dsc_test signs scan-300.pdf (254 MB)
- [x] Edit text cuts off a word wider than the paragraph's box: "SAVEDBYCTRLS" added to the heading "Page 1" is saved as
      "SAVED". Run. (engine edit_text, laid out in the paragraph's own width)
      Fixed with "a word longer than its paragraph was wide", in the first section above

### Code review by Codex, 0.9.19 and Android 0.6.10 (found 2026-12-18; fixed 2026-12-23; in 0.9.20 and Android 0.6.11)

Codex reviewed ac540f7 and reproduced 31 of these with the released Linux AppImage, the frontend in headless Chromium
with Tauri commands faked, or the TypeScript in Node; 4 (12, 26, 27, 31) were traced in the source only. Its full report,
with steps to reproduce each, is docs/REVIEW-CODEX-0.9.19.md. Numbers are Codex's. Checked against the code
by Claude (2026-12-18): 01, 06, 07, 10, 11, 12, 13, 25, 26, 34, 35 (all as described); the rest not yet.

Fix first: files lost or overwritten (06, 07, 14), then edits saved or lost unasked (01–05).

Files lost or overwritten

- [x] 06 · A failed PNG export deletes the file it couldn't write over. With one page the output is the name chosen,
      and it's put on the list of files to remove on failure before the write (src-tauri/src/convert.rs, the image
      loop: files.push before std::fs::write). Remove only files this run created; write under a temporary name and
      rename
      Fixed 2026-12-23: see the review of the fixes, above
- [x] 07 · Saving to another file deletes "<input>.paginaut-tmp" beside the input, which can be a copy kept after an
      earlier failed save. tmp is named from the input and removed after every save, also when nothing was written
      there (src-tauri/src/engine/mod.rs, save_with: tmp, and remove_file(&tmp) after open_saved). Remove it only
      when this save made it; unique names
      Fixed 2026-12-23: a name of its own for each save, and only a file this save made is removed (engine/mod.rs,
      beside; save_test)
- [x] 14 · Converting to Markdown that then fails (the .md can't be written) has already written its pictures over
      existing ones in <name>_files/ (src-tauri/src/markdown.rs: pictures first, the .md last). Stage all, then put
      in place
      Fixed 2026-12-23: the pictures are written beside the old ones and put in place only when the .md is written; a
      failure puts the old ones back (markdown.rs, Pictures)
- [x] 08 · Split by bookmarks can give two parts one file name (bookmarks "A", "A", "A (2)": both later parts are
      "<name> - A (2).pdf"), and the second write replaces the first (src/ui/PagesUI.tsx, the names for parts;
      engine save_parts). Keep counting up until the name is unused among the parts too; the engine refuses
      duplicate paths before writing anything
      Fixed 2026-12-23: names are counted up until none of the parts has them (src/names.ts), and the engine refuses
      two parts with one name before writing anything (insert_test, unit-test)
- [x] 30 · Converting a page twice to Excel (--pages 1,1) makes two sheets both called "Page 1", which Excel refuses
      (src-tauri/src/convert.rs, sheet names). Unique names, case ignored, after trimming to 31 characters
      Fixed 2026-12-23: sheet names are unique, case ignored, after trimming (cli-test)

Edits saved or lost without asking

- [x] 01 · "Save rotations automatically" can save a deletion: rotate, then delete a page within 1.2 s, and the timer
      (set when only rotations were unsaved) saves everything and clears Undo. Nothing cancels it, and it doesn't check
      again when it fires (src/pages.ts, maybeAutoSave). Cancel it on any other edit and check onlyRotations again
      when it fires
      Fixed 2026-12-23: any other edit cancels it, and when it fires it saves only if rotations are still all there is
      (pages.ts, onlyTurned). Tried in the app (app-test)
- [x] 02 · Ctrl+W while typing in a form field closes the tab without asking: the unsaved check runs before the
      field's write (widget_set) has finished (src/store.ts close; src/main.tsx; src/forms.ts). Wait for pending
      field and editor writes first, on closing a tab and a window
      Fixed 2026-12-23: see the review of the fixes, above
- [x] 03 · Edits made while a PDF save runs are lost: when the save finishes, the tab takes the saved state (pages
      as they were when the save began), is marked clean and Undo is cleared (src/pages.ts save; src/main.tsx).
      Block edits while saving, or keep the ones made since
      Fixed 2026-12-23: changes already on their way are waited for, and while the file is written the document takes
      none and says why (api.ts, holdChanges; pages.ts, whileSaving). Tried in the app (app-test)
- [x] 04 · Markdown typed while it saves is marked saved: on completion the editor's current text becomes s.saved,
      not the text that was written (src/markdown.ts; src/ui/MarkdownPane.tsx). Keep the string sent and compare
      Fixed 2026-12-23: the text that was written is what counts as saved, and saves of one file go one after another
      (markdown.ts, saveMarkdown). Tried in the app only without typing on during the save
- [x] 05 · Markdown: Save a copy as PDF within 450 ms of typing writes the preview from before the last edits, then the
      tab takes the PDF's path and is marked clean, so the .md edits are never saved (src/ui/Toolbar.tsx;
      src/markdown.ts; src/pages.ts). Build the PDF from the current text; the .md tab stays as it was, unsaved
      (one counter of edits, checked when a save finishes, would also do for 03 and 04)
      Fixed 2026-12-23: the pages are made from the text as it is now first, and the tab stays on the .md, unsaved.
      Tried in the app (app-test)

Wrong results reported as success

- [x] 09 · Redact: after a Find, changing the words without finding again leaves Mark all on, and it marks the old
      matches (src/ui/RedactPane.tsx; src/redact.ts). Clear results when the query or options change
      Fixed 2026-12-23: what was found belongs to the words, options and document it was found for; anything else takes
      Mark all away. Tried in the app (app-test)
- [x] 19 · Redact: the Aadhaar preset says "Nothing found" when a page couldn't be checked (area_texts failed and is
      read as no text; src/redact.ts). Say which pages couldn't be checked, with a retry
      Fixed 2026-12-23: it says how many possible matches couldn't be checked and on which pages, with "check again".
      Not seen in the app
- [x] 11 · CLI repair reports the pages asked for, not the ones saved: broken.pdf reported 1,000 pages for a file of
      756. cli.rs save ignores the DocInfo save_with returns and prints order.len() (src-tauri/src/cli.rs, save).
      Report the saved count and say how many were lost
      Fixed 2026-12-23: `pages` is what was saved, and `pagesLost` how many were left out (cli.rs; cli-test)
- [x] 12 · CLI: an in-place save (repair abc.pdf -o abc.pdf) whose copy back over the file fails returns Ok with
      not_saved set, and the CLI reports it saved (same place; the desktop checks not_saved). Exit nonzero and name
      the kept copy
      Fixed 2026-12-23: exit 1, and the message names the copy that was kept (cli.rs and its unit test)
- [x] 10 · Office conversion cache key lowercases the path (src-tauri/src/office/mod.rs, convert), so on Linux
      Report.docx and report.docx of the same size and time share one PDF. Lowercase only on Windows (and macOS)
      Fixed 2026-12-23: lowercased only where the file system ignores case (office/mod.rs)
- [x] 16 · CLI: an empty --pages "" copies every page, and split --parts ";" succeeds with no files (cli.rs page_list
      and split). Refuse empty selections with exit 2
      Fixed 2026-12-23: an option with nothing given for it is exit 2 (cli-test)
- [x] 29 · CLI merge with a locked file gives exit 1 "failed" with the internal PASSWORD: / WRONG_PASSWORD: text,
      not exit 3 "password" as docs/CLI.md says (cli.rs merge). Map it as open does
      Fixed 2026-12-23: exit 3 "password", naming the file (cli-test)
- [x] 28 · CLI render reports the DPI asked for, not the one used: the engine uses at least 36 (--dpi 12 gives
      36 dpi), and convert caps at 600 where render doesn't (cli.rs; engine page_image; convert.rs). Same limits,
      or report the DPI used
      Fixed 2026-12-23: --dpi outside 36 to 1200 (render) or 36 to 600 (convert) is refused (cli-test)
- [x] 32 · CLI render --pages 2,2 lists one file twice (named by page number; the second write replaces the first).
      Number repeats apart, or refuse them
      Fixed 2026-12-23: the second picture is "name-002 (2).png" (cli-test)
- [x] 15 · Repeating a page (pages --pages 3,3,2) makes the copies one page object, so rotating one rotates both
      (native/paginaut.c rearrange). Copy the page dictionary for each repeat
      Fixed 2026-12-23: each repeat is a page of its own (paginaut.c, rearrange; cli-test)

Hangs, leaks and stale state

- [x] 13 · Read and Book: a regular expression that can match nothing (^) hangs Find in a block starting with an
      emoji. On an empty match lastIndex goes up by one, into the emoji's surrogate pair, and with the u flag the
      same empty match comes back forever (src/reflow/find.ts, searchFlow). Step a whole code point
      Fixed 2026-12-23: an empty match steps a whole character on (src/words.ts, unit-test)
- [x] 22 · Read and Book: Whole word finds nothing in "café", "東京" or "привет": \b only knows ASCII letters, even
      with u (src/reflow/find.ts). Check boundaries with \p{L}\p{N} or Intl.Segmenter
      Fixed 2026-12-23: words are letters, marks and digits of any script, in Read and Book, on the page and in Redact
      alike (src/words.ts; paginaut.c, whole_word; redact_test, unit-test). A match that runs over two lines is now one
      hit, not two
- [x] 20 · Find counts deleted pages and goes through pages in the file's order, not the order shown, before saving
      (src/search.ts; Viewer.ts). Map shown pages to the file's and skip removed ones
      Fixed 2026-12-23: find goes by the pages shown, in their order, also when they change during a search
      (src/hits.ts, src/search.ts; unit-test). Tried in the app (app-test)
- [x] 21 · Find: a new query with no matches leaves the old highlight on the page (src/search.ts;
      src/ui/Overlays.tsx). Clear highlights when the query changes and on zero hits
      Fixed 2026-12-23: highlights go when the words change and when nothing is found. Tried in the app (app-test)
- [x] 33 · Read mode: closing Find within 140 ms of typing still highlights and jumps afterwards (src/actions.ts, the
      delayed search isn't cancelled). Cancel the timer on close
      Fixed 2026-12-23: closing Find cancels it, for each tab (actions.ts). Not tried in the app
- [x] 18 · Split by file size: deleting a page after the plan is made leaves the plan for the old pages ("pages NaN,
      1-2"; the save gets null as a page) (src/ui/PagesUI.tsx). Drop the plan when the pages change
      Fixed 2026-12-23: the plan belongs to the pages it was made for, and is made again when they change; a late
      answer is dropped. Not tried in the app
- [x] 23 · Compare: closing it while a document is still opening leaves that document open in the engine
      (src/compare.ts). Check the comparison is still current when each open returns, and close it if not
      Fixed 2026-12-23: a document that opens after the comparison was closed is closed (compare.ts, openSide). Not
      tried in the app
- [x] 24 · Markdown: a preview that finishes after its tab was closed is never closed, and the old one is closed
      twice (src/markdown.ts). Check the tab still wants it; close it otherwise
      Fixed 2026-12-23: a preview nobody wants any more is closed when it arrives, and each only once (markdown.ts).
      Not tried in the app
- [x] 34 · A tab with deleted pages moved to another window shows the old page count: attachTab sets pageCount from
      info, not from the order (src/windows.ts). Use d.edits.order.length
      Fixed 2026-12-23: the count is the order's (windows.ts). Tried in the app (app-test)
- [x] 35 · Recent: reopening a file keeps its first "opened" time, so Home shows the old age. rememberFile puts
      opened: Date.now() before ...prev, which overwrites it (src/store.ts). Set opened after, on a real open only
      Fixed 2026-12-23: set when the document has opened, over the old one (store.ts). Not tried in the app

Linux

- [x] 17 · AppImage CLI: relative paths are read from inside the AppImage (its launcher changes to usr/), so
      "info abc.pdf" isn't found and "-o out.pdf" is written inside it. Tested with --appimage-extract-and-run on
      Debian 13 (src-tauri/src/main.rs; docs/CLI.md, LINUX.md). Keep the caller's folder (OWD, which the AppImage
      runtime sets) before reading paths
      Fixed 2026-12-23: paths are read from the folder the command was given in: OWD, else the AppImage's own process,
      else PWD (app.rs, started_in; also files opened from a terminal, whole_paths). Run on Ubuntu with the 0.9.19
      AppImage unpacked and the new program in it: `info abc.pdf` and `-o out.pdf` work, the old program fails. A whole
      new AppImage hasn't been built yet
- [x] 27 · Print: Stop does nothing while the PDF to print is being made, and the job still reaches the printer
      (src-tauri/src/print_linux.rs doesn't read PRINT_STOP). Check it before sending; source only
      Fixed 2026-12-23: Stop is looked at while the pages are made and right before sending; once it's sent the bar
      says "Sending to the printer…" and has no Stop (print_linux.rs, PrintBar.tsx). No printer to try it with
- [x] 31 · Shelf: Book.epub and book.epub in one folder show as one, and the folder picker refuses a folder that
      differs only by case (src-tauri/src/shelf.rs lowercases paths; src/shelf.ts). Compare by case on Linux
      Fixed 2026-12-23: paths are compared with case on Linux (shelf.rs, shelf.ts)

Android

- [x] 25 · Two different files both named scan.pdf (same page count, no title) share one reading record (bookmarks,
      place), even with different fingerprints and locations (src/mobile/records.ts). Don't fall back to name when
      the fingerprints disagree
      Fixed 2026-12-23: a name only counts when the fingerprints don't disagree (records.ts, findRecord; unit-test)
- [x] 26 · Share fails ("This file can't be shared") for a file found by the all-files shelf: it's a file:// path,
      and FileProvider only covers the app's own folders (PaginautPlugin.kt; res/xml/file_paths.xml). Share a copy
      from the cache. Source only; try on a phone
      Fixed 2026-12-23: a file from outside the app's folders is shared as a copy from the cache, removed later
      (PaginautPlugin.kt, file_paths.xml). Not compiled and not tried on a phone yet

### Windows (0.9.19; reported 2026-12-17; fixed 2026-12-23; in 0.9.20 and Android 0.6.11)

- [x] After recognizing text (OCR), selecting text on the page selects something other than the text under the
      cursor. Seen on an image-only flyer (a textile company's poster: two columns of feature lines in a box, a row
      of fabric tiles below, a contact strip at the bottom): pressing on "Cotton" in the first line of the left
      column selected a large block from there across the right column and down through the fabric tiles and the
      photos to the contact strip, plus a short piece after "Kurta Fabrics, Terry Towels". The selection didn't
      follow the words under the cursor at all.
      Not looked into yet. Places to start: the shape and order of the words the OCR layer writes (one run per
      line, or whole blocks; reading order across columns), how the text layer places them (src/ocr.ts,
      src-tauri/src/engine/ocr.rs), and whether text written as invisible (render mode 3) gets the right size
      and position in the page's text layer
      Fixed 2026-12-23, three causes: the frame and the photos were written into the page as "words" of one huge space
      (Tesseract reports them so), which also scrambled the order of the lines (ocr.rs, is_word, xy_order); MuPDF picks
      the nearest letter without looking at lines or columns, wrong on ordinary text too; and a selection across the
      page ran in that order. The nearest line is looked for first now, in the same column (paginaut.c, nearest_line).
      A flyer made like the one described: of 728 drags over single lines 476 went wrong before (416 on its ordinary
      text), none now, also in a file saved with the old layer's blanks left out (select_test); tried in the app. A
      page recognized and saved by an older version selects right too, but keeps its scrambled order until its text is
      recognized again. The reporter's own file wasn't there to try

### Windows (0.9.15; reported 2026-11-25; fixed the same day, not released; not tried in the running app yet)

- [x] The Markdown pane is wider than the other panes on the right (Organize, Sign, Redact, Convert, Reading).
      Wanted: the others made as wide as Markdown, not Markdown made narrower.
      Cause: every pane is .signpane, 360 px wide; .mdpane alone overrides it to 440 px (src/styles.css, .mdpane).
      Fix: .signpane 440 px and the .mdpane override gone. Things sized for 360: SignPane.tsx INNER = 292 (the
      drawing pad, 360 less padding) has to follow, and the tool panes (toolpanes.ts) share .signpane, so they widen
      too (as panes-one-width wants)
      Fixed: every pane is 440 px; the drawing pad is 372. Panes now slide in from the side bar and back out to it
      (styles.css pane-in and pane-out; src/ui/PaneSlot.tsx keeps a closed pane a moment to show it go)
      Then (same day): 440 px took too much of a window that isn't maximized. The width follows the window now:
      28% of it, between 320 and 440 px (styles.css --pane-w); the drawing pad takes the pane's width when it opens
- [x] Clicking a side bar button feels slow the first time (the pane opens late); later clicks are quick.
      Likely cause: a document fitted to the width (the default, below) is zoomed again whenever the space beside it
      changes. Opening a pane narrows the viewer, Viewer.onResize fits it again at a new zoom, and every page in view
      is drawn anew at that zoom, sharp pass and all. The second time, those bitmaps are still in the render
      cache (kept by zoom), so it's quick. Some panes also ask the engine for something when they first show
      (Convert: api.convertOptions; Markdown: reads the file). Not measured yet. The opening size below would help
      too: a page narrower than the window doesn't have to zoom when a pane opens
      Fixed by the reading width below: it doesn't change while there's room for 940 px beside a pane (from about a
      1440-wide window up), so opening a pane draws nothing anew. Fit width still zooms; not measured
- [x] A document opens fitted to the window's width, which is too big on wide screens (16:9, 16:10 and wider).
      Wanted: it opens with room on both sides, about as a Markdown file's page shows at 117% on a 1920-wide window
      (the page roughly half the window's width, the rest left empty); the zoom that gives will differ by document.
      Plus one button that comes back to this size.
      Cause: a file with no place kept in Recent opens at { fit: "width" } (src/ui/App.tsx, TabView: v.restore); the
      viewer has only "width" and "page" fits (src/render/Viewer.ts, FitMode and fitZoom), and "width" goes up to
      400%. Needs a third fit, the width up to a comfortable reading width (a share of the view, or a most-width in
      px), as the default for new files, kept like the others (tab.fit, Recent), with its own button beside fit width
      and fit page in the status bar, and a shortcut (Ctrl+1 and Ctrl+2 are taken by fit page and fit width)
      Fixed: a third fit, "read" (Reading width): the width, up to 940 px or half the view, whichever is wider
      (Viewer.ts READ_W, readWidth; a spread gets that per page). New files open with it; a file in Recent opens as it
      was left, so files opened before keep fit width until it's pressed. Its button is beside fit width and fit page
      (status bar and View), in the zoom menu and the command list, Ctrl+3. Changing fit is animated as zoom steps are
- [x] Settings › Keyboard shortcuts: its two columns are wider than the dialog, so the second is cut off and the
      dialog scrolls sideways; long names ("Switch tab (last used first)") wrap onto four lines beside their keys.
      Wanted: one column.
      Cause: .keys is a grid of two 1fr columns, and every kbd has white-space: nowrap (styles.css, the kbd rule), so
      the longest keys ("Ctrl+= / Ctrl+− · Ctrl+wheel · pinch") set a column's least width and push the second past
      the dialog's 760 px. The @media (max-width: 700px) that goes to one column looks at the window, not the dialog,
      so it never applies there. Fix: .keys one column; let a long kbd wrap
      Fixed: one column; keys take up to 60% of a row and wrap
- [x] A Markdown file's page isn't sharp: its text looks soft (seen at 117%, with Dark pages on).
      Not found yet: the engine draws a Markdown page exactly as a PDF's (render_now, MuPDF lays out the Markdown)
      and the viewer asks for the same sharp pass. Suspects, to check by putting the same page as a PDF beside it:
      Dark pages (.night: invert(0.9) and contrast(0.92) turn black on white into light grey on dark grey, softer
      edges, the same for PDFs); MuPDF's built-in fonts for Markdown (thin Courier-like monospace for code), drawn
      without hinting, next to the app's own text that Windows draws with ClearType; or the page placed at a
      fraction of a pixel (Viewer.ts, the page's translate), which blurs a bitmap
      Found in the code: the last, and for every document, not Markdown only. A page is placed at a fraction of a
      pixel, and its sharp bitmap (whole pixels, at the zoom rounded to 0.001) is stretched to the page's size in CSS
      px, which rarely comes out whole: the browser resamples it by a hair, enough to soften small text. Fixed: pages
      are placed on whole device pixels and the sharp bitmap is shown at exactly its own pixels (Viewer.ts place,
      sizeHi). Dark pages still lowers the contrast (as it's meant to). Whether this was all of it needs a look in
      the running app

### Android (reported 2026-11-26, on a phone)

- [x] Settings: swiping sideways through the colour themes moves the whole Settings sheet up and down. A thumb
      swipes in an arc, not a straight line, so the swipe also goes a little down, and the sheet follows it.
      Wanted: browsing themes leaves the sheet where it is (or moves it far less).
      Cause: useDragDown (src/mobile/Sheets.tsx) starts pulling the sheet down once a touch has gone 8 px down and
      never looks at sideways movement, so a swipe that starts on .theme-strip and dips 8 px turns into a pull.
      Likely fix: decide the direction once, at the threshold: if the touch has gone further sideways than down,
      the gesture belongs to the strip (maybe = false) for the rest of the touch; and/or never start a pull from
      inside a sideways scroller (.theme-strip). Same check worth making for any other sideways strip in a sheet
      Fixed (not built or tried on a phone yet): useDragDown decides the direction before pulling. A touch that
      goes 8 px sideways before it goes as far down is never a pull; a pull needs more down than sideways, and over
      .theme-strip (the only sideways strip in a sheet) twice as much. A straight pull down still closes the sheet
      from anywhere on it, the strip included

### Android (0.6.6; reported again 2026-11-21, on a phone)

- [x] Opening a PDF from another app while Paginaut isn't running still fails at random: sometimes it opens,
      sometimes "This file isn't there any more (moved or deleted)". The 0.6.6 fix (read at once, asked again
      once 0.7 s later; see Fixed below) made it rarer, not gone.
      Likely: the sending app's provider (Gmail, WhatsApp hand attachments over through their own) answers "not
      found" for longer than 0.7 s while it starts or fetches the attachment.
      Changed for 0.6.7 (built 2026-11-21, release/android; on the Pixel 9 emulator a PDF sent while Paginaut
      was stopped opened 6 times in 6; not yet on a phone): asked again with growing waits for up to about 8 seconds
      (PaginautPlugin.kt openSent, SENT_PATIENCE), once more when the page takes the file (takeIntent), and the
      page shows "Opening…" meanwhile (src/mobile/open.ts, checkIntent). To check on the phone: Gmail and
      WhatsApp, Paginaut closed, several times each. If it still fails, the next thing to look at is whether
      Android's grant for the file reaches Paginaut on those starts (a SecurityException would say "can no
      longer open", not "isn't there", so the message points at the provider)
      Found 2026-12-10 (Android 0.6.10): it failed when Android had ended Paginaut in the background while it was
      still in Recent apps. Android then builds the activity again with its first intent (the file opened back
      then, whose permission has ended) and hands the new one over before PaginautPlugin has loaded, so the plugin
      never heard of it and read the old file instead. Reproduced on the Pixel 9 emulator with 0.6.9 (am kill, the
      first file deleted, a second one sent: "isn't there any more", the second never opens).
      Fixed: MainActivity.onNewIntent keeps the new intent as the activity's own (setIntent), and a start that
      brings back an ended app (saved state, or launched from history) doesn't take its first intent as newly sent
- [x] Android: back to Paginaut long after leaving it with Home (Android had ended it), "Opening…" for about
      8 seconds and then "This file isn't there any more" (or "can no longer open"), when the file had come from
      another app: the same first intent read again. Fixed: not read again (above); the document that was open
      opens again from Recent, from its kept copy, where you were (src/mobile/open.ts OPEN_NOW, quietly)
- [x] Android: the error log missed the errors seen on screen from Android's side (a sent file that couldn't be
      opened, reopening from Recent, sharing, printing): only engine errors and crashes were in it. Fixed: those
      commands' failures are logged too (src/mobile/native.ts LOGGED)

### Code review of Android 0.6.10 and web pages to PDF (2026-12-10; all fixed and checked the same day)

- [x] Android: a restore could open a document from an earlier session (the "open now" note outlived swiping the
      app away); now cleared on every fresh start (open.ts checkIntent, first check)
- [x] Android: a launcher's own intent (no file) cleared the restore; only an intent with a file counts now
      (MainActivity.onNewIntent, sentDoc)
- [x] Android: a file sent just before Android ended the app was dropped on restore; the files the page took are
      remembered (the last 32, MainActivity.markTaken), and one never taken still opens. (Remembering only the last
      one brought the original bug back when a second file had come since: caught on the emulator.)
- [x] Android: the shelf's background cover reading no longer logs (native.reopenQuiet), so it can't fill the log's
      limit; a quiet restore no longer takes a document off Recent
- [x] Web pages to PDF: the hidden window may only show the page itself (a page could send it to a private file of
      yours, printed instead); load is matched by file, not by the URL's spelling (webpdf.rs allowed, same_file)
- [x] Web pages to PDF, Windows: offline also answers every web request "blocked" before it leaves, a cross-site
      iframe's and workers' included (DevTools' offline doesn't reach other processes). Checked: offline, a local
      server saw no request from a page with an image, a fetch and a cross-site iframe; online it saw all four
- [x] Web pages to PDF, Linux: GTK's file printer by its translated name (glib dgettext "gtk30"); an online and an
      offline conversion at once no longer share one WebKit context (its proxy stays with it). Not tried on a
      non-English desktop (WSL has no GTK translations)
- [x] Web pages to PDF: the last Paginaut window closing ends a conversion's hidden window, so Paginaut doesn't run
      on with nothing on screen (appwindows.rs; not tried by hand)

### Code review, whole codebase (found 2026-11-13; read from the code, none checked by running yet)

After five passes everything has been read, native/paginaut.c included (all 14,000 lines, in the fifth pass). Only
glanced at: HelpDialogs.tsx, Logo.tsx, ToolFrame.tsx, SortToggle.tsx. In paginaut.c the PDF/A checker (the last 4,500
lines) was read for memory safety and plain logic, not against the PDF/A standard itself.

Most serious first. Read in full for this: lib.rs, app.rs, desk.rs, engine/mod.rs, engine/pool.rs, net.rs, update.rs,
piper.rs, ocr.rs, fonts.rs, addons.rs, shelf.rs, prefs.rs, sigstore.rs, appwindows.rs, office/libre.rs, mobile.rs,
store.ts, pages.ts, speech.ts, search.ts, RenderManager.ts, update.ts; parts of paginaut.c, dsc.rs and
PaginautPlugin.kt.

- [x] Security: opening an attachment can run a program. attachment_open compares the name's extension with the RISKY
      list as it is, and free_path cleans the name but not the extension: an attachment called "invoice.exe " (a
      space at the end) has the extension "exe ", passes, is written as a file Windows stores as invoice.exe, and is
      opened. "x.exe::$DATA" passes the same way. Old Office files that can carry macros (doc, xls, ppt, dot, xlt)
      aren't on the list although docm and xlsm are. A list of what may be opened (documents, pictures, text, as
      open_path has) on a tidied name would close the whole kind. (src-tauri/src/desk.rs, attachment_open and RISKY;
      src-tauri/src/engine/mod.rs, free_path)
      Fixed: a list of what may be opened (documents, pictures, text, sound and video: desk.rs OPENABLE) on the name
      tidied as Windows stores it; everything else is only saved. Old Office formats (doc, xls, ppt) are among what
      isn't opened. Unit test desk::tests
- [x] Signing into a new file that already exists, then failing (PIN cancelled, timestamp service unreachable),
      deletes that file. sign copies the document straight over the target before signing and removes the target on
      failure; nothing is written beside it first. (src-tauri/src/engine/mod.rs, sign)
      Fixed: signing always writes beside the target (<name>.signing.tmp) and takes its place only when it worked.
      dsc_test checks a file at the new name survives a cancelled signing
- [x] Installing an update can throw away changes made while it downloads. Unsaved changes are looked for before the
      download (update.ts installUpdate, appwindows::others_dirty), but the app quits (app.exit) after the download
      and the installer's start, minutes later, without looking again or asking. (src-tauri/src/desk.rs,
      update_install; src/update.ts)
      Fixed: update_install only downloads and checks; the page then looks at its tabs again, and update_run looks at
      the other windows again, before the installer starts. With changes found, the downloaded installer is kept for
      the next try
- [x] Security, to confirm: a signature is checked over whatever its /ByteRange names. Nothing checks that the range
      starts at 0 and that the gap in it is exactly the signature's /Contents, so a made-up PDF could show a valid
      signature over a document whose visible content isn't in the signed bytes. fo_sigs_json's comment still lists
      a "whole" field it doesn't write. Not checked: whether MuPDF's pdf_validate_signature already refuses this.
      (src-tauri/native/paginaut.c, fo_sigs_json and fo_sig_data; src-tauri/src/desk.rs, signatures)
      Fixed: confirmed (MuPDF hashes whatever the range names). fo_sig_data now refuses a signature unless its range
      is [0 a b c] within the file and the bytes left out are exactly the hex string holding that signature
      (check_byte_range); such a signature shows as one that can't be relied on. Read from the code and tried on
      Paginaut's own signatures (dsc_test: one, two, in place); no forged file was made to try it
- [x] Two saves can run at once. save looks at tab.saving before its waits (the PDF/A check and question) and sets
      it only after them: with rotations saved automatically, Ctrl+S right after a rotation and the 1.2 s timer can
      both get through, and the second applies the same rotations and page order to the file already saved.
      (src/pages.ts, save)
      Fixed: a tab is marked as saving from the first line of save (a set of tabs entered), not after its questions
- [x] Downloading two Piper voices at once on a fresh install: both download Piper itself into the same
      piper.zip.part and unpack into the same piper.part, so one or both fail ("didn't match the expected one").
      Only a second download of the same voice is refused. (src-tauri/src/piper.rs, get_runtime; desk.rs,
      piper_download)
      Fixed: one download of Piper itself at a time; the second waits (Stop still works) and then finds it there
- [x] Linux: PDF/A saving stops with a fault on a font whose name isn't plain ASCII. find_fc counts letters and uses
      the count as a byte position (raw[..i]). (src-tauri/src/fonts.rs, find_fc)
      Fixed: find_fc goes by letters. Not run on Linux yet
- [x] Signing in place fails ("Couldn't replace…") while a search or Read mode is still reading the file, after the
      PIN was entered: the signed copy is put in place with one rename, where save_with tries for 3 seconds
      (copy_with_retry) for this very reason. (src-tauri/src/engine/mod.rs, sign)
      Fixed: the signed copy takes the file's place with a rename, then copy_with_retry (3 s) as saving does
- [x] Saving a picture writes a different file than the one chosen: the extension is swapped for the picture's own
      kind after the dialog, so "scan.png" becomes "scan.jpg" and overwrites one that's there without asking;
      "report.v2" becomes "report.jpg". (src-tauri/src/desk.rs, picture_save)
      Fixed: the chosen file is the one written; only a name with no extension gets the picture's own, and then never
      over a file that's there
- [x] Closing Find within 160 ms of typing still runs the search: highlights appear with the bar closed.
      clearSearch doesn't stop runSearch's timer; the timer is also one for all tabs, so typing in another tab's Find
      drops the first tab's search. (src/search.ts)
      Fixed: clearSearch stops the waiting search; each tab has its own timer
- [x] Security, low: an update's version isn't signed. latest.json is read as it comes and only the installer is
      checked against the key, so an old signed installer can be offered as a newer version (and apt is run with
      --allow-downgrades). Needs someone who can change the release's files but not the key. (src-tauri/src/update.rs)
      Fixed for 0.9.14: the version in the signed file name (the signature's trusted comment) must be the one
      latest.json offers (update.rs signed_version).
- [x] Clicking a voice's sample twice while it loads plays it twice over itself; the first can't be stopped.
      (src/speech.ts, playSample; see also the open sample bug below)
      Fixed: each sample asked for is counted and only the latest plays; a second click on a loading sample stops it
      (speech.ts stopSample)
- [x] A fault while drawing a page leaves its request unanswered: the worker catches it, but the answer is never
      sent, so the page stays blank with no message and the request counts as running. Only search and the like are
      guarded per page. (src-tauri/src/engine/pool.rs, worker; engine/mod.rs, render)
      Fixed: render runs guarded, so the fault is the page's error and the request ends
- [x] Android: a file sent again from the same place opens the kept copy when its name and size match, even if its
      content changed. (PaginautPlugin.kt, open)
      Fixed: the kept copy is used only when its fingerprint (size, first and last 64 KB) matches the source's; a
      source that can't be compared is copied again. Not built or run on Android yet
- [x] "View signed version" after a save that kept its copy beside the file (couldn't replace it) cuts the wrong
      file: the offsets are the copy's, the bytes are read from the original path. (src-tauri/src/desk.rs,
      signed_version: Doc::path where Doc::file is meant)
      Fixed: reads Doc::file, and only the bytes the signature covers
- [x] Any failure of a search with Regular expression or Whole word on says "That pattern isn't valid", also when
      the file couldn't be read. (src/search.ts)
      Fixed: "That pattern isn't valid" only for MuPDF's "regcomp failure" on a pattern the user typed; a pattern that
      runs too long says so; anything else is said as it is
- [x] Saving rotations automatically has one timer for all tabs: a rotation in a second tab within 1.2 s cancels the
      first tab's save, and a tab closed within 1.2 s gets "Couldn't save: document … is not open". (src/pages.ts,
      maybeAutoSave)
      Fixed: a timer per tab, and a tab closed meanwhile isn't saved
- [x] Setting up LibreOffice, or downloading an OCR language, can be started twice (two windows, a double click):
      both write the same .part file, and for LibreOffice the second start clears a Stop just pressed. Only Piper
      voices refuse a second start. (src-tauri/src/desk.rs, office_install and ocr_download)
      Fixed: both refuse a second start while one runs
- [x] Two windows saving a signature at the same moment: one is lost (the list is read, changed and written with no
      lock; prefs.rs has one for its file). (src-tauri/src/desk.rs, sig_add and sig_delete)
      Fixed: sig_add and sig_delete hold one lock from reading to writing
- [x] Windows: one very long entry among the installed fonts ends the listing there (any error from RegEnumValueW
      stops it, also "more data"): fonts after it are missing from themes and count as not installed for PDF/A.
      (src-tauri/src/fonts.rs, reg_values and reg_pairs)
      Fixed: an entry too long for the buffers (now 16,384 and 4,096 letters) is skipped and the listing goes on;
      reg_values is gone (reg_pairs' names)
- [x] Marking for redaction that fails partway leaves the marks made so far showing on the pages (the step is taken
      back in the document, but the pages kept in memory aren't dropped, as annot_edit does).
      (src-tauri/src/engine/mod.rs, redact_mark)
      Fixed: the pages kept in memory are dropped on failure (also when removing marks fails)
- [x] Read aloud: one failed reading of a page's words is kept, so the word being read is never marked on that page
      again until the text is made anew. (src/speech.ts, pageLayout)
      Fixed: a failed reading is forgotten, so the next word asks again
- [x] A page's text read at the very moment of an edit can be kept from before the edit (text() has no check like
      list()'s edit_rev). (src-tauri/src/engine/mod.rs, Doc::text)
      Fixed: text() checks edit_rev before keeping, as list() does

Second pass, the same day. Read for it: compare.rs, convert.rs, office/mod.rs, office/com.rs, engine/mupdf.rs,
engine/ocr.rs, engine/sandbox.rs, print.rs, windows.ts, main.tsx, edits.ts, annots.ts, forms.ts, ocr.ts, redact.ts,
dsc.ts, mobile/open.ts, the first third of Viewer.ts, and the capability files. Most serious first.

- [x] Web links on PDF pages don't open, on Windows, Linux and Android. Both capability files give
      "opener:allow-open-url" and nothing that says which addresses (not "opener:default" or
      "opener:allow-default-urls"); tauri-plugin-opener 2.7.0 refuses every address when none is allowed, and the
      click swallows the error. Read from the plugin's code, not tried. When allowed, only http, https and mailto
      should be: the address comes from the PDF (file:, ms-…: and \\server links would open too).
      (src-tauri/capabilities/default.json and mobile.json; src/render/Viewer.ts, loadLinks)
      Fixed: both capability files allow https, http and mailto addresses, and the page checks the same before asking
      (Viewer.ts openableLink); another kind of link, or one that can't be opened, is said in a toast. Not tried in
      the running app yet
- [x] Privacy: what Sanitize takes out, and pages and comments deleted, are still in the saved file. An ordinary
      Save of a PDF adds the changes to the end of the file (that's what makes it quick) unless redactions were
      applied (MuPDF then insists on a full write). So after Sanitize (metadata, scripts, attached files, comments)
      or deleting a page, Save leaves the old content in the file's earlier bytes, where it can be read back. A
      save after any of these should write the file afresh. (src-tauri/src/engine/mod.rs, save_with: the
      incremental branch)
      Fixed: a save after a page was deleted, or after Sanitize, a deleted comment or attached file, an edit of text
      or pictures, removed recognised text or changed properties (Doc::took_out), writes the file afresh. Except a
      signed file: its signatures cover the earlier bytes, so it's still only added to. save_test: a deleted page
      makes the file smaller and its text is on no page
- [x] A signature that a later change made invalid still shows as valid. fo_sigs_json gives "invalidAt" (MuPDF's
      pdf_validate_signature: a change the signature doesn't allow was saved after it; -2 damaged), and nothing in
      the app reads it: verdictOf goes by the signed bytes and the certificate alone. (src/dsc.ts, verdictOf and
      describe; src/ui/SigPanel.tsx)
      Fixed: the engine also gives what a signature allows after it ("mdp": its certification level, "lock": locked
      fields). One that certifies with no changes allowed and has changes after it, or that limits changes and has
      more than form filling and signing after it (MuPDF's invalidAt), is not valid; with comments allowed, or a
      history that can't be read, it's a warning (dsc.ts laterChange). An ordinary signature isn't judged by
      invalidAt: MuPDF counts any added comment or signature field as a change, which such a signature allows. Not
      tried on a certified file (none among the test files)
- [x] Ctrl+S leaves out the form field being typed in: a field's text goes to the document when the field is left
      (or Enter), and Ctrl+S saves without that. The text still shows, so the form looks saved. The same for a text
      box (comment) still open. (src/main.tsx, the Ctrl+S key; src/forms.ts, commit; src/annots.ts, editText)
      Fixed: Save first hands over the field or text box in use and waits for edits under way (store.ts settleEdits);
      Ctrl+S in a text box reaches Save
- [x] Recognized text that fails partway (and Remove recognized text) still leaves an undo step in the document,
      while the app is told it failed and counts none: Undo is out of step from then on, and the tab isn't marked
      changed. apply_ocr and remove_ocr call end_op where annot_edit now calls abandon_op.
      (src-tauri/src/engine/ocr.rs)
      Fixed: abandon_op on failure, and the pages kept in memory are dropped
- [x] The page turns are handed to the C side without their count: fo_write_document reads rot[order[k]] whatever
      the list's length. A convert to text, or Save as PDF of a file that isn't a PDF, with a list shorter than the
      highest page reads past its end (wrong turns, or a crash). apply_page_edits passes and checks the count.
      (src-tauri/src/engine/mupdf.rs, write_document and convert_to_pdf; native/paginaut.c, fo_write_document)
      Fixed: the turns are filled out with 0 up to the highest page named before they're handed over (mupdf.rs
      order_and_turns)
- [x] Document properties: a title, subject or keywords over 1 KB is read cut short (a 1024-byte buffer), and
      Apply writes all four back, so the rest is lost. (src-tauri/src/engine/mupdf.rs, metadata; engine/mod.rs,
      set_properties)
      Fixed: a longer value is read again whole
- [x] Windows: when Word, Excel or PowerPoint stops answering during a conversion, Paginaut gives up after 3
      minutes and leaves it running, hidden, with the file open ("check for its window", but it has none to see).
      The file stays locked until the program is ended in Task Manager. (src-tauri/src/office/com.rs, run)
      Fixed: the copy of the program started for the conversion (the one new process of it) is ended when it stops
      answering, and the message says so; a copy the user had open is left. Not tried with a program that hangs
- [x] Moving a tab to a new window lets go of it before the new window has it. If that window's page never starts
      (or it's closed at once), the document stays open with its unsaved changes and no tab anywhere.
      (src/windows.ts, moveToNewWindow)
      Fixed: a window that goes before its page took the tab hands it back to the window it came from (or any left)
- [x] Signing into a new file accepts the name of a PDF open in another tab (Save refuses that).
      (src/dsc.ts, finish)
      Fixed: refused as Save refuses it
- [x] Android: a big file read in place stays held when its password is cancelled or it can't be unlocked
      (closeCurrent lets go of such files; this path doesn't). (src/mobile/open.ts, openPicked)
      Fixed: let go on every way out of openPicked that doesn't show the file. Not built or run on Android yet
- [x] Convert to pictures numbers the files by the page's place in the file, not as shown: after moving or deleting
      pages, "report-9.png, report-1.png…". Excel's sheets ("Page 9") the same. (src-tauri/src/convert.rs)
      Fixed: files and Excel's sheets are numbered as the pages are shown (the request carries each page's place)
- [x] A conversion stopped or failed partway leaves what it wrote: half a TIFF at the chosen name (over a file
      that was there), the first pictures of many. (src-tauri/src/convert.rs)
      Fixed: a TIFF is written beside its name and put there when whole; pictures written before a stop or failure are
      deleted
- [x] The pages box takes "1-5" but not "1 - 5" or "3 to 8", which its pattern was written for (the text is split
      at spaces first). (src/ocr.ts, parsePages)
      Fixed: spaces around a range's mark are taken out before the text is split
- [x] A drop-down you can type in ignores "read only", and two pages in view with a field of the same number share
      one list of choices (the list's id repeats). (src/forms.ts, create)
      Fixed: read only is set, and each list has an id of its own

Third pass, the same day. Read for it: engine_link.rs, pkcs11.rs, defaults.rs, officetext.rs, xml.rs, flow.rs,
docx.rs, markdown.rs, tiff.rs, tts.rs, snap.rs, print_linux.rs, engine/table.rs, most of engine/pdfa.rs, the first
half of engine/pdfhtml.rs, the rest of dsc.rs's Linux side and the start of its Windows side, native/cbr.c,
native/ocr.cpp, all of PaginautPlugin.kt and MainActivity.kt, the rest of Viewer.ts, markdown.ts, print.ts,
actions.ts, textedit.ts, office.ts, compare.ts, sign.ts, extract.ts, pagesize.ts, stamps.ts, shelf.ts,
reflow/model.ts, find.ts and overrides.ts, mobile/records.ts, main.tsx, speech.ts, search.ts, shelf.ts and flow.ts,
ui/SecureUI.tsx and most of ui/PagesUI.tsx. Most serious first.

- [x] Moving a Markdown tab to another window loses what was typed in its source and not yet saved. The source is
      kept by the tab's key in the window it was opened in; the move doesn't take it along, and the old window
      forgets it when the tab leaves. The new window reads the file from disk again, still shows the tab as changed,
      and Save then offers Save as PDF. (src/markdown.ts, sources; src/windows.ts, pack and busy)
      Fixed: the source (as typed, and as last saved) travels with the tab (markdown.ts packMdSource / adoptMdSource),
      and the pages are made again from it in the new window
- [x] A Markdown file that isn't UTF-8 (Windows-1252, UTF-16) is read with its other letters turned into "�", and
      saving writes that back over the file. A UTF-8 file's byte order mark is dropped on save. Such a file should
      be read in its own encoding, or opened read-only. (src-tauri/src/desk.rs, markdown_read and markdown_save)
      Fixed: read in its own encoding (UTF-16 by its mark, else Windows-1252) and opened read-only, as chosen: the
      pane says why and offers "Save a UTF-8 copy", which opens the copy to edit. A UTF-8 file's byte order mark is
      kept on saving. Unit test desk::tests::markdown_encodings; not tried in the running app yet
- [x] Android: opening a file that's read where it is while it's already held drops the new one's link. Such a file
      always gets the same link (direct/<its address, hashed>/<name>): the second open deletes and remakes the
      folder and replaces the held handle without closing it, and when the first one is let go that closes the
      second's handle and deletes its link. Easiest to meet: tapping a book on the shelf while the shelf is still
      reading that book's cover (just after new books were found). The book fails to open, or opens and then Print,
      Share and coming back after the engine restarts fail. Also "Open with" from Files for the file that's open.
      (PaginautPlugin.kt, open, openDirect and release; src/mobile/shelf.ts, fillCovers)
      Fixed: every open of a file read in place gets a folder of its own (PaginautPlugin.kt directDir), so two opens
      of one file don't share a link or a handle. Not built or run on Android yet
- [x] Android: a bad book on the shelf can get the document you're reading refused. When the engine stops, each
      document with something under way takes a strike; a cover being drawn for the shelf has no strike (and no
      refusal) of its own. So a damaged book whose cover stops the engine twice in two minutes gets the open,
      healthy document closed as "stopped the engine twice", and the bad book is tried again on every scan.
      (src-tauri/src/engine_link.rs, strike, engine_stopped and cover)
      Fixed: an engine that stops while a cover is drawn is put down to that book, not to the open document; a book
      whose cover stops the engine twice isn't tried again until Paginaut starts anew (engine_link.rs covering,
      bad_covers). Not built or run on Android yet
- [x] A signature made with an expired certificate shows as valid on the signer's own word about when it signed.
      The certificate is judged at the time the signature claims (on Linux also at the time of a timestamp from a
      service that isn't trusted), and "expired" is shown green: "valid when it signed, expired since". Without a
      trusted timestamp nothing proves when it was signed; that case should read as a warning.
      (src-tauri/src/dsc.rs, verify on both systems; src/dsc.ts, verdictOf)
      Fixed: "expired" is valid only with a trusted timestamp; otherwise a warning that says nothing proves when it
      was signed. Linux no longer judges the certificate at the time of a timestamp it doesn't trust
- [x] A table saved as Excel gets wrong numbers when the figures use a decimal comma: every comma is taken out
      before the number is read, so "12,5" becomes 125 and "1.234,56" becomes 1.23456 (percentages the same). A
      comma should count as a thousands mark only when groups of two or three digits follow it; otherwise the cell
      should stay text. (src-tauri/src/engine/table.rs, number and percent)
      Fixed: a comma counts as a thousands mark only before groups of three digits (or twos before a last three, as in
      1,23,456); otherwise the cell stays text. Unit-tested
- [x] Linux: converting Office files to PDF into a chosen folder writes them next to it under a name with a
      backslash in it ("out\report.pdf"): the path is put together with "\\". Names already taken are also compared
      in lower case, where Linux keeps Report and report apart. (src/office.ts, runConvert)
      Fixed: the path is put together with the folder's own separator, and names taken are compared with pathKey. Not
      run on Linux yet
- [x] Compare: changing an option or swapping sides while a comparison runs starts another without stopping the
      first. The first keeps going in the engine and Stop no longer reaches it (its number was replaced).
      (src/compare.ts, compareAgain and swapSides)
      Fixed: the comparison still running is stopped before the next starts
- [x] Android: the cache tidy can delete the copy of the document just opened. A tidy already under way is reused
      by a later call, and doesn't know the copy that call asked to keep. (src/mobile/records.ts, tidyCache)
      Fixed: a running tidy keeps every copy asked to be kept by the calls it serves, checked again just before
      deleting. Not built or run on Android yet
- [x] A short line at the top or bottom of a page made only of the letters i, v, x, l, c, d, m is taken for a
      Roman page number and left out: "CV" at the head of a résumé, "Civil", "Mid", "DVD". Read and Book modes and
      read aloud drop it, and so do Save as Word and Markdown. A real Roman numeral should be asked for (and a
      small one). (src/reflow/model.ts, PAGE_NUMBER; src-tauri/src/flow.rs, page_number)
      Fixed: only a real, small Roman numeral in one case counts (i to lxxxix: flow.rs roman_folio, model.ts
      isPageNumber). Unit-tested
- [x] Linux: a timestamp is put into the signature without checking it is the one asked for (the same random
      number, the same hash of the signature). A wrong or replayed answer is embedded and signing says it worked.
      (src-tauri/src/dsc.rs, the Linux add_timestamp)
      Fixed: the answer must hold this request's random number and the hash of this signature, or signing fails saying
      so. Compiled and its tests pass on Linux; not tried against a service that answers wrongly
- [x] Save as Markdown writes "\2024. A year" for a paragraph that starts with a number and a dot, and the
      backslash shows: Markdown takes a backslash only before punctuation. The dot is what needs it ("2024\.").
      The test expects the wrong form. (src-tauri/src/markdown.rs, escape_start)
      Fixed: the backslash goes before the dot (or bracket); the test expects that now
- [x] Compare reads an Excel file's text one place off after an empty entry written as <si/> in its list of
      shared text (Excel itself writes <si><t/></si>; other tools may not). (src-tauri/src/officetext.rs,
      shared_strings)
      Fixed: <si/> counts as an entry
- [x] Edit text: with a picture selected, the one-key shortcuts still run (the selection box has the focus, not a
      text field), so R turns the whole page. (src/main.tsx, the keys; src/textedit.ts)
      Fixed: letters typed with a picture selected don't reach the app's shortcuts
- [x] Protect: when checking the permissions password fails (not a wrong password: the call itself), nothing is
      said. (src/ui/SecureUI.tsx, unlock)
      Fixed: said: "Couldn't check the password: …"

Fourth pass, the same day. Read for it: the rest of dsc.rs (Windows signing and checking), engine/pdfhtml.rs,
engine/pdfa.rs, officetext.rs and compare.rs; dragghost.rs, base64.rs; api.ts, skin.ts, themes.ts, modes.ts,
panes.ts, toolpanes.ts; reflow's BookView, ReadView, LayoutEditor and render; the mobile screens (Reader, Sheets,
Library, ShelfView, Storage, select, state, native, nav); every file in src/ui; EngineService.kt and
RefusedActivity.kt; and parts of paginaut.c (see the note at the top).

- [x] Book mode: text written without spaces (Chinese, Japanese, Thai) can't be split across pages, since a
      paragraph is only cut at a space. A paragraph taller than a page is put whole on one page and its end is cut
      off, never shown. (src/reflow/BookView.ts, fit and paginate)
      Fixed: a paragraph can be cut between letters of scripts written without spaces (never before a mark or closing
      punctuation), and text with nowhere to cut that fits is cut between any two letters instead of being put whole
      on one page. Not tried in the running app yet
- [x] Attaching a file whose name is very long (511 bytes or more, about 170 Chinese or Hindi letters) when the PDF
      already has an attachment of that name hangs the app: the numbered name ("name (2)") is cut back to the same
      name, so the search for a free one never ends. (src-tauri/native/paginaut.c, fo_pdf_attachment_add)
      Fixed: the name the numbers are added to is cut short enough (at a whole letter) that they fit
- [x] Split by bookmarks: two bookmarks whose names differ only in capitals ("Summary", "SUMMARY") get the same
      file on Windows, so one part replaces the other and the message still counts both. (src/ui/PagesUI.tsx,
      SplitDialogInner, plan)
      Fixed: names are counted as the system tells files apart, so the second gets "(2)"
- [x] Read and Book modes keep their place as a count of paragraphs. After pages are moved or deleted (from the
      sidebar, while reading) the text is built again and the old count points somewhere else, so the view jumps.
      (src/ui/Reflow.tsx, ReflowHost; tab.reflowBlock)
      Fixed: when the text is made anew the place is found again by the page of the file it was on and how far into it
- [x] An e-book made from a PDF with more than 512 fonts: text in the fonts after the 512th isn't drawn, on screen
      or in Save as PDF, and nothing says so. (src-tauri/native/paginaut.c, fo_pinned_pdf, MAX_FONTS)
      Fixed: the font table grows with the fonts named
- [x] Save as repaired EPUB leaves out a first or last line of a page made only of the letters i, v, x, l, c
      ("Civil", a lone "I"): it's taken for a Roman page number. (src-tauri/src/engine/pdfhtml.rs, is_folio)
      Fixed: is_folio uses the same Roman numeral test (flow::roman_folio)
- [x] The table tool asks the engine again after each change to its lines and shows whichever answer comes last,
      so after two quick changes the cells can be those of the earlier lines. (src/ui/TableUI.tsx, the effect on
      cols and rows)
      Fixed: an answer for earlier lines is dropped
- [x] Android, Document info: Created and Modified ignore the date's time zone, so they're hours off (and near
      midnight a day off). The desktop reads the zone. (src/mobile/Sheets.tsx, pdfDate)
      Fixed: read as the desktop reads it. Not built or run on Android yet
- [x] Page numbers: "Start numbering at" 0 and Bates "From" 0 turn back into 1, though both boxes allow 0.
      (src/ui/StampUI.tsx, HeaderDialogInner)
      Fixed: 0 stays 0; only an empty box is 1
- [x] Sign pane: "Goes in the form's field … on page N" gives the page's number in the file, not where it's shown
      after pages were moved or deleted. (src/ui/CertSection.tsx)
      Fixed: the page's number as shown
- [x] Attached files: a file pinned to a page that has been deleted is listed as on "page 0".
      (src/ui/ExtractUI.tsx, Attachments)
      Fixed: it says "on a deleted page"
- [x] Compare: with the list narrowed to one kind (Added, say), F7 and the arrows still stop at the differences
      that are hidden. (src/ui/CompareUI.tsx, step)
      Fixed: F7 and the arrows step through the differences the list shows
- [x] Convert: after the last page the progress reads one page too many ("Page 11 of 10…").
      (src/ui/ConvertPane.tsx)
      Fixed: never more than the total
- [x] Book mode in a narrow window shows one page but its bar still says two ("5–6 of 200").
      (src/ui/Reflow.tsx, BookBar)
      Fixed: one number when one page is shown
- [x] Android, Settings and Storage: with no copies kept it says "0.1 MB of copies". (src/mobile/Storage.tsx,
      sizeText)
      Fixed: "0 MB"

Fifth pass, the same day. Read for it: the rest of native/paginaut.c, start to end.

- [x] Save as PDF/A can crash on a font whose LastChar is above 255 (or FirstChar below 0): its widths are written
      again over that range from a list of 256, read past its end. Needs an embedded simple font with one drawn
      letter whose width is wrong. (native/paginaut.c, pa_put_widths and the Type 3 loop in pa_font_use)
      Fixed: a simple font's FirstChar and LastChar are kept to 0…255 wherever a code is used (pa_font_use,
      pa_put_widths); its own Widths are still read from where they start. Read from the code; no such font among the
      test files (pdfa_test passes as before)
- [x] After a redaction, a text edit, a picture edit or removing hidden text on a page, that page's recognised
      text (OCR layer) can no longer be removed and the page isn't counted as having one: the page's content is
      written again as one stream, without the mark the layer is found by. (native/paginaut.c, stamps_aside,
      is_ocr_stream, fo_ocr_apply)
      Fixed: a page whose layer is about to be written into its content is marked (PaginautOCRMerged), counts as
      having a layer, and Remove recognized text takes the layer out as hidden text is taken out. Removing hidden text
      clears the mark. Not tried on a recognised page yet
- [x] Inserting pages from a PDF can copy the whole of that PDF in: a form button (any comment but a link) that
      goes to a page brings that page along, and with it every page of the file. The saved file is far bigger and
      still holds the pages left out. (native/paginaut.c, insert_pdf_pages, is_internal_link)
      Fixed: comments and form buttons lose what jumps to a page of the file they come from (/Dest, GoTo in /A, /AA
      and /Next) before they're copied; the button stays. Read from the code; insert_test passes, with no such button
      among the test files
- [x] Sanitize, scripts: scripts on a form field that has several boxes (they sit on the field, not on its boxes)
      and on bookmarks are left in. (native/paginaut.c, fo_pdf_sanitize, drop_scripts_in)
      Fixed: the form's fields themselves and the bookmarks are gone through too
- [x] Page labels that start again with the same style (two reports in one file, each numbered from 1) run on
      after any page is moved or deleted: the second report becomes 50, 51, 52. (native/paginaut.c, write_labels)
      Fixed: a page continues the numbering before it only within its own range of labels; another range starts at its
      own first number. meta_test: two reports stay two after a page is deleted

Cleanup:

- [x] Removing every watermark leaves the empty "Watermark" layer in the file, which other readers still list.
      (native/paginaut.c, fo_stamp_remove, watermark_layer)
      Fixed: the page lets go of the layer, and when no page uses it the layer leaves the document. stamp_test checks
      a saved copy
- [x] A photo loaded while making a signature is kept in memory until the window closes (its object URL is never
      revoked). (src/ui/SignMaker.tsx, Photo, load)
      Done: the address is let go once the picture has loaded (or failed)
- [x] Save as Word keeps every page's pictures in memory, then the zip writer copies them all again; its sizes and
      places are 32-bit and its file count 16-bit, unchecked, so past 4 GB (a long colour scan) it writes a file
      Word can't open. Save as Markdown also holds every picture before writing any.
      (src-tauri/src/engine/table.rs, zip; src-tauri/src/docx.rs and flow.rs, document)
      Done: pictures are read one at a time as they're written (flow.rs PicRef), and the zip is written straight to a
      file beside the target (engine/table.rs Zip) with Zip64 records past 4 GB or 65,535 entries. Save as Markdown
      writes each picture as it comes. Unit test for the Zip64 count; a 4 GB document wasn't made
- [x] Compare counts each word's place from the start of its paragraph or cell again: slow for very long ones.
      (src-tauri/src/compare.rs, tokens)
      Done: counted on from the word before
- [x] com.rs reads "Visible" the same way in three places (convert_on_this_thread).
      Fixed: read once
- [x] The signature panel copies everything a signature covers twice into memory, per signature (a 900 MB scan:
      about 1.8 GB each); signed_version reads the whole file to write its start. (src-tauri/native/paginaut.c,
      fo_sig_data; src-tauri/src/desk.rs)
      Done: fo_sig_data hands over the buffer it read (fz_buffer_extract), read at the range's size; signed_version
      reads only the signed bytes (lot 1)
- [x] "A progress event per 1%" is written out four times, two with `done - last` (which underflows if progress
      ever starts over) and two with saturating_sub. (src-tauri/src/desk.rs)
      Fixed: one progress_step, which also counts progress that starts over
- [x] "Open, and give the kept password if it's asked for" is written out seven times. (src-tauri/src/engine/mod.rs)
      Done: Document::unlocked_with (eight places)
- [x] git_blob_sha1 is in ocr.rs and in piper.rs.
      Done: one, in net.rs
- [x] verify and verify_file read the key and signature the same way twice (update.rs); reg_values is reg_pairs
      without the data (fonts.rs).
      Done: key_and_signature in update.rs; reg_values went in lot 1

### Read aloud voices (reported 2026-11-10, Windows and Linux)

- [x] Listening to a voice sample in Settings › Read aloud and then closing Settings leaves the sample playing to the
      end. Nothing stops it when the Read aloud tab or the dialog goes away: playSample only stops a sample when it's
      clicked again, another sample starts or it finishes. Closing Settings (and leaving the Read aloud tab) should
      stop it. (src/speech.ts, playSample; src/ui/SettingsDialog.tsx, ReadAloud)
      Fixed: the Read aloud tab stops the sample when it goes away (leaving the tab or closing Settings)
- [x] Very few Indian English voices. The downloadable list has none: the Piper catalogue has English only for
      Great Britain (9) and the United States (22), no en_IN, so it's American and British accents only. Windows'
      own voices on the user's PC are David, Zira and Mark (all US); Windows has Indian English voices (Heera, Ravi)
      only with the English (India) speech pack installed. To look at: other en_IN Piper voices or a newer catalogue,
      telling people how to add Windows' English (India) voices, and showing Indian English as its own entry in the
      language list. (src-tauri/src/piper_voices.rs from tools/piper-catalog.py; src/ui/SettingsDialog.tsx)
      Fixed: checked the Piper catalogue again (2026-11-21): still English only for Great Britain and the United
      States, no en_IN, and Paginaut's list already has every Indian voice it has (Hindi, Malayalam, Marathi, Telugu).
      Settings › Read aloud on Windows now says Windows' English (India) speech pack has Heera and Ravi, with a button
      that opens Windows' speech settings to add it (desk.rs speech_settings_open); once added they're in the voice
      list. Choosing English among the natural voices says they're American or British only. Not tried with the speech
      pack installed

## Fixed

### Found while taking the Play Store screenshots (2026-11-22, Android 0.6.8; fixed the same day, not released)

- [x] An EPUB's Contents can't be tapped: every entry is greyed out, with no page number (Standard Ebooks' books,
      EPUB 3 nav and NCX alike). MuPDF gives an e-book's outline entries only a link and leaves their page at -1;
      outline_rec read only the page. (src-tauri/native/paginaut.c, outline_rec) Windows and Linux too.
      Fixed: an entry without a page has its link resolved (fz_resolve_link_dest), with its place on the page.
      On Android, Contents leaves page numbers out in Read and Book, which number their own pages
- [x] Book and Read mode show an empty white box where an e-book's picture should be (Alice, Standard Ebooks).
      The book's CSS gives pictures a white background; MuPDF fills it where the picture's box starts, at the foot
      of a page whose picture moved on to the next, and the reflow took that white shape for a figure.
      (src-tauri/native/paginaut.c, reflow_blocks) Windows and Linux too.
      Fixed: in e-books, nearly white filled shapes are left out of the reflow (background_shape)
- [x] Android: after a display-size or font-size change, files sent from another app ("Open with", Share) are
      ignored until Paginaut is restarted. The change recreated the activity, and the plugin kept the old WebView.
      Fixed: MainActivity handles density, font scale and the other remaining changes itself
      (AndroidManifest.xml configChanges), so it isn't recreated
- [x] Android: a whole page fitted by height (comics and PDFs on square or wide screens) is partly covered by the
      bars floating over it. Fixed: "page" fit keeps room for the bars (Viewer.setFitReserve, from the bars' heights
      in Reader.tsx); tall pages on phones are fitted by width and look as before

### Found while adding the watermark preview (2026-11-09, Windows and Linux; fixed the same day, next release 0.9.11)

- [x] A text watermark is drawn solid whatever its opacity (20% came out as full red). fo_stamp_text wrapped the
      text in a group with the opacity, and MuPDF's PDF writer leaves a group's opacity out. Pictures were right
      (their opacity goes with the picture). (src-tauri/native/paginaut.c, fo_stamp_text)
      Fixed: the opacity goes with each piece of text drawn (st_device). stamp_test checks a red watermark at 20%
      comes out pale

### Found while fixing the code review (2026-11-09, Windows and Linux; fixed the same day, next release 0.9.11)

- [x] A save that fails after it started writing (disk full, the target locked by another program) throws away every
      unsaved change in the engine: save_with reopens the file from disk on failure, because the page order and
      rotations were already applied to the document in memory. The tab still says it has changes and its Undo
      steps point at nothing; what's shown is the file as it was last saved. Needs the document kept as it was
      (apply page edits to a copy, or only when the save can't fail any more). (src-tauri/src/engine/mod.rs, save_with)
      Fixed: what the save changes in the document (page order and rotations, the page tree, smaller pictures) is one
      step of the undo journal, taken back when writing fails, so the document and its undo steps are as before.
      Full writes are made from a copy of the document opened on its own (MuPDF's full write tidies the document it
      writes, which couldn't be taken back), Save as writes beside the target first, and an in-place save checks
      the file can be written before starting. If the file can't be replaced at the very end, the saved copy beside
      it is kept and the document goes on from it ("your changes are kept… save again"). After a failed save the
      tab may still count as changed after undoing everything (an extra "Save changes?" at worst), and Redo is
      cleared. save_test: Save as into a folder, in-place saves on a file another program holds, then a save that
      works

### Code review, Windows and Linux (found 2026-11-05; fixed 2026-11-09, next release 0.9.11)

Most serious first.

- [x] Unsaved redactions, text edits, picture edits and Sanitize don't reach search, Read and Book mode or Compare:
      those keep reading the file on disk, so a word just redacted is still found by search and still shows in Read
      mode until the file is saved. redact_apply, edit_text, picture_edit and sanitize never set content_edited
      (page size, stamps, inserted pages and OCR do). (src-tauri/src/engine/mod.rs)
      Fixed: every edit of page content goes through one method, Doc::content_changed (see the cleanup below).
      redact_test checks that a search no longer finds removed text before saving
- [x] A comment that fails halfway (bad picture data, font or icon) stays in the document as an undo step while the
      app shows an error, and the app's Undo gets out of step with the engine's. annot_edit calls end_op instead of
      abandon_op on failure. (src-tauri/src/engine/mod.rs, annot_edit)
      Fixed: abandon_op on failure. redact_test checks a stamp with a bad picture leaves no change behind
- [x] Linux: Save as onto an existing file whose name differs only in case (Report.pdf → report.pdf) writes the
      changes into Report.pdf and then shows report.pdf unchanged. same_file compares lowercased paths.
      (src-tauri/src/engine/mod.rs, same_file)
      Fixed: Windows still ignores case; Linux compares the files themselves (device and inode), so the same file
      reached another way (a link, a case-insensitive disk) is still known
- [x] Closing a tab while its file is still loading (an Office file being converted, a big scan) leaves the document
      open in the engine until Paginaut quits; on Windows the file stays locked. closeTabNow only closes documents
      whose info has arrived. (src/store.ts, closeTabNow and loadTab)
      Fixed: a closed tab is marked; loadTab closes a document that arrives for one
- [x] Attachments that can run programs are opened: the blocked list only covers Windows types, so .desktop, .sh,
      .run, .AppImage, .py, .pl and .deb open on Linux, and .msix, .appx, .appinstaller, .ps1xml, .settingcontent-ms,
      .jnlp and macro-enabled Office files (.xlam, .ppam, .dotm, .xltm, .potm, .ppsm) open on Windows.
      (src-tauri/src/desk.rs, RISKY)
      Fixed: those and more (Windows script hosts, Access databases, .xlsb, Linux scripts, packages and launchers);
      one list on both systems
- [x] Linux: with report.pdf open, opening Report.pdf (a different file) just shows report.pdf's tab. Paths are
      compared lowercased in about 15 places in the page code, so Recent positions, OCR dismissals and layout fixes
      are shared between such files too. (src/store.ts, openFiles; also shelf.ts, ocr.ts, PagesUI.tsx, App.tsx,
      reflow/overrides.ts, ConvertPane.tsx)
      Fixed: store.ts pathKey/samePath (case ignored on Windows only) used in all of them, and in appwindows.rs for
      "open in another window". Layout fixes saved on Linux before are still found under their old key
- [x] "Save a copy as" moves the tab onto the copy: later saves go into the copy, and the original never gets the
      edits. (src/pages.ts, save)
      Fixed: the copy is written from the document in memory (save_parts) and the tab stays on its file, edits still
      to save there. A copy over the file itself is an ordinary save; one over a file open in another tab is
      refused. The buttons and menus now say "Save a copy" (they said "Save as", which reads as moving)
- [x] "Keep it PDF/A" changes the document before saving; if the save then fails (file locked, disk full) those
      changes stay in memory with no step in the app's history, and the next Undo undoes them instead of your last
      edit. (src/pages.ts, save: pdfaKeep before api.save)
      Fixed: the fixes are a step in the tab's history as soon as they're made, so Undo stays in step whatever the
      save does (see the open bug above for what a failed save does to the rest)
- [x] Signing a PDF made from an Office file into a new file still treats the signed copy as made from the Office
      file: the tab goes by the Office file's name, and saving or signing in place is refused. sign() doesn't clear
      `converted` as save_with does. (src-tauri/src/engine/mod.rs, sign)
      Fixed: sign() clears it after signing into a new file
- [x] Closing a tab may leave copies of its document open on idle worker threads (up to 8 whole documents) until
      some other job arrives: maintain() can wake a worker just before it starts waiting, and the wakeup is lost.
      (src-tauri/src/engine/pool.rs)
      Fixed: maintain() (and shutdown) change the epoch under the queue's lock, which workers hold from checking it
      to waiting
- [x] A crash inside one page of a search or Read mode scan means it never reports finishing: the search keeps
      spinning, and the worker copies aren't let go. (src-tauri/src/engine/pool.rs and scan_pages in engine/mod.rs)
      Fixed: each page's work runs guarded (engine::guarded); a fault becomes that page's error, so the job ends
      and says so. Text recognition's runners too. A file that can't be opened again for a scan is an error now,
      not an empty finished scan
- [x] Saved signatures can get the same id (added, one deleted and another added within the same second); deleting
      one then deletes both. (src-tauri/src/desk.rs, sig_add)
      Fixed: ids from the time in nanoseconds, made unique among the saved ones
- [x] Linux: the default author of comments and redaction marks is empty (user_name reads Windows' USERNAME, not
      USER). (src-tauri/src/app.rs)
      Fixed: USERNAME, then USER, then LOGNAME
- [x] Redact: the Phone pattern also marks the last 10 digits of longer numbers (account and card numbers): no word
      boundary when there's no +91 or 0 in front. (src/redact.ts, PATTERNS)
      Fixed: a word boundary in front when there's no prefix
- [x] Windows: a font name like "C:x.ttf" reaches outside the fonts folder (read by font_bytes, deleted by
      font_remove). fonts::file doesn't refuse ':'. (src-tauri/src/fonts.rs)
      Fixed: only one plain file name is taken (no ':', no folders, no drive or stream), and the path must sit
      directly in the fonts folder
- [x] A missing file can stay in Recent: forgetFile compares paths exactly, rememberFile ignores case.
      (src/store.ts)
      Fixed: both use samePath

Smaller cleanups found in the same review:

- [x] Opening a PDF reads every page just to check whether its page labels are plain 1, 2, 3 (slow on files of
      thousands of pages, and it pushes the viewer's pages out of the cache); check the catalog's /PageLabels first.
      (src-tauri/src/engine/mod.rs, page_labels)
      Done: no /PageLabels, no labels; otherwise they're worked out from the label ranges (label_of, unit-tested)
      without loading a page
- [x] Redact patterns with a check (Aadhaar) ask the engine for the text under each hit one at a time: thousands of
      round trips on a long statement. Batch them by page. (src/redact.ts, checkHits)
      Done: area_texts reads a page's text once for all its hits (fo_area_texts_json)
- [x] Updates read the whole downloaded installer (up to 400 MB) into memory to check its signature; minisign can
      check it in pieces. (src-tauri/src/update.rs, download)
      Done: update::verify_file checks it in 1 MB pieces (old-style signatures, which sign the bytes themselves,
      are still read whole); tested with the release key's test file
- [x] content_edited is set by hand in each editing method, which is how four of them were missed; set it in one
      place where page content changes. (src-tauri/src/engine/mod.rs)
      Done: Doc::content_changed; doc_step takes whether a step changes page content
- [x] Paths are compared with ad-hoc toLowerCase() in about 15 places; one helper that ignores case on Windows only
      would fix the Linux bugs above together. (src/)
      Done: store.ts pathKey/samePath
- [x] "Write next to the target, then rename" is written out three times and the copies differ: save_flattened
      writes straight to the target, so a failed flatten leaves half a file. (src-tauri/src/engine/mod.rs: merge,
      save_parts, save_flattened)
      Done: one write_beside, used by all three

### Android (0.6.5; fixed 2026-11-09, in Android 0.6.6; checked on the emulator, not yet on a phone)

- [x] Opening a PDF from another app (Gmail, WhatsApp: Open with › Paginaut) while Paginaut isn't running: the app
      starts and says "This file isn't there any more (moved or deleted)". Opening the same file again from the other
      app, with Paginaut now running, works. Reported 2026-10-31.
      The message is the FileNotFoundException branch of copyThenResolve in
      src-tauri/gen/android/app/src/main/java/app/paginaut/reader/PaginautPlugin.kt; on a cold start the shared
      file's URI is read before it can be opened (or after the grant that came with it no longer applies)
      Fixed (in code): the sent file is read as soon as Android hands it over (PaginautPlugin.load / onNewIntent start
      the copy at once), not seconds later when the page asks; and a "not found" from the sending app's provider is
      asked again once, 0.7 s later, before it's believed. On the emulator (0.6.6, debug and release) a file sent
      while Paginaut was closed opened every time. To check on a phone: Gmail and WhatsApp, Paginaut closed

### Windows (0.9.10; fixed 2026-11-09, next release 0.9.11)

- [x] Redact: the Redact pane opens on the right over the document, hiding part of the page instead of making
      room for it. Reported 2026-10-31 (src/ui/RedactPanel.tsx)
      Fixed: Redact is a pane like Sign and Convert (src/ui/RedactPane.tsx): the page makes room, and it has a
      button on the side bar. Another pane taking the place ends redacting; another PDF tab coming forward takes it
      over
- [x] Redact: dragging over text marks a rectangle instead of selecting the text, although the pane says "Drag over
      text to mark it. On scans and pictures, drag a box." Reported 2026-10-31
      Found: dragging over real text marks the text (checked on text-1000.pdf); a box is marked where the letters are
      part of the picture, as in Maharashtra Times.pdf (a web page saved with its text as shapes), which looks like
      text but has none to select. Fixed: the first time that happens Paginaut says so and how to mark words (OCR
      first), the pane's hint says it, and the box shows while dragging (next entry)
- [x] Redact: nothing is drawn while dragging out a box; the mark only shows after the mouse button is let go.
      Reported 2026-10-31
      Fixed: the box is drawn as you drag whenever it's what will be marked (no text under the drag, or "Mark boxes
      even over text" on); over text the selection shows as before
