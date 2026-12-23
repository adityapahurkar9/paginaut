**35 findings** in [Paginaut v0.9.19](https://github.com/adityapahurkar9/paginaut/tree/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455) at `ac540f7ef5a0`. The reviewed main branch and release tag pointed to the same commit. All source links below are pinned to that revision.

**14 high · 17 medium · 4 low**

I reproduced 31 findings in the release or a controlled test and identified four by tracing the source. Severity reflects potential impact. The evidence label describes what the test actually exercised.

**Fix first**

- Protect existing files during export and save cleanup (06, 07, 14). A failed PNG export deleted the file it could not write.

- Prevent unintended saves and discarded edits (01–05). Test with delayed replies and keyboard shortcuts.

- Verify output identity, redaction targets and completeness before reporting success (08–12). A repair reported 1,000 pages for a PDF containing 756.

# How to read the evidence

- **CLI** (11) used the released Linux x86-64 AppImage. **CLI + stub** (1) used that binary with a stand-in for LibreOffice to isolate cache behavior.

- **UI** (10) exercised the built desktop frontend in headless Chromium with simulated Tauri commands. These tests establish what the UI displayed and requested. Native side effects are inferred where indicated.

- **Module** (9) exercised the repository’s TypeScript in Node 24, with controlled responses where needed. **Source** (4) identifies a code path that still needs an end-to-end test.

**Reproduction setup**

Use disposable inputs and outputs in a writable test directory. For brevity the examples omit the `paginaut-cli` prefix. With the AppImage use `--cli` and substitute absolute paths except in finding 17. The sample `abc.pdf` has three 216 × 288 point pages labeled Page 1 through Page 3. The file `one.pdf` contains one such page. CLI page numbers start at 1. Internal page arrays start at 0.

# High priority

## 01 · Rotation autosave also commits a subsequent page deletion

**UI** · [src/pages.ts:37-57](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/pages.ts#L37-L57), [L70-95](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/pages.ts#L70-L95), [L361-382](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/pages.ts#L361-L382) · [src/ui/SettingsDialog.tsx:140](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/SettingsDialog.tsx#L140)

Enable “Save rotations automatically” (described as “PDFs only, when nothing else changed”). Open a three-page PDF, press `R`, then delete the first page within 1.2 seconds. The timer checked for rotation-only edits when scheduled. When it fired, it checked only that the tab still existed. The UI requested an in-place save with page order `[1,2]` and cleared Undo on success. This can permanently remove a page without an explicit save.

**Recommendation**  Cancel pending autosaves on other edits. Recheck the setting and rotation-only condition after pending field edits settle. Test deletion, reordering and form entry during the delay.

## 02 · Closing a tab can discard the last form entry without asking

**UI** · [src/store.ts:421-433](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/store.ts#L421-L433), [L521-534](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/store.ts#L521-L534) · [src/main.tsx:139-146](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/main.tsx#L139-L146), [L171-178](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/main.tsx#L171-L178) · [src/forms.ts:104-119](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/forms.ts#L104-L119), [L234-252](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/forms.ts#L234-L252), [L262-277](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/forms.ts#L262-L277)

Start with a clean PDF. Type in a text field and press `Ctrl+W` while the field has focus. With a delayed field write, the UI sent `widget_set` followed by `close_document` and removed the tab without a prompt or save. The close decision reads the unsaved flag too early. In the control run, `Ctrl+S` waited and sent `save_document`.

**Recommendation**  Await pending editor and widget writes before testing for unsaved changes on both tab and window close. A failed write should keep the editor open.

## 03 · A slow PDF save erases edits made while it runs

**UI** · [src/main.tsx:166-177](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/main.tsx#L166-L177), [L232-237](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/main.tsx#L232-L237) · [src/pages.ts:308-316](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/pages.ts#L308-L316), [L361-382](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/pages.ts#L361-L382), [L245-257](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/pages.ts#L245-L257)

Rotate a two-page PDF, press `Ctrl+S`, hold the save response and press `Delete`. The order changed to `[1]` and Undo was available. Completing the earlier save restored `[0,1]`, marked the tab clean and removed Undo. The earlier request contained both pages.

**Recommendation**  Disable edit commands, including keyboard shortcuts, from the moment the save takes its snapshot, or preserve and replay edits made after that revision. Test with a delayed save response.

## 04 · Markdown typed during a save is incorrectly marked saved

**Module** · [src/markdown.ts:76-82](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/markdown.ts#L76-L82), [L104-112](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/markdown.ts#L104-L112) · [src/ui/MarkdownPane.tsx:72-96](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/MarkdownPane.tsx#L72-L96)

Save the text `first`, delay the write response, and change the text to `second`. The write received `first`. On completion the code copied the current editor value into `s.saved`, leaving `second` marked clean. Closing at that point can lose the second edit.

**Recommendation**  Record the exact string submitted for each write. On completion compare the current buffer with that string and keep later changes marked as unsaved. Serialize overlapping writes.

## 05 · Saving a PDF copy can drop unsaved Markdown changes

**Module** · [src/ui/Toolbar.tsx:75-76](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/Toolbar.tsx#L75-L76) · [src/markdown.ts:75-97](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/markdown.ts#L75-L97), [L148-153](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/markdown.ts#L148-L153) · [src/pages.ts:308-325](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/pages.ts#L308-L325), [L378-381](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/pages.ts#L378-L381) · [src-tauri/src/desk.rs:1207-1214](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/desk.rs#L1207-L1214), [L1270-1277](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/desk.rs#L1270-L1277)

Edit an `.md` file, choose File → Save a copy as and choose a PDF. Completing the dialog before the 450 ms preview update sent the old document to the PDF writer. The tab then adopted the PDF path and cleared its unsaved flag without writing the Markdown. The queued preview even received the new `.pdf` path. Waiting for a preview can fix the PDF content, but still leaves the edited source unsaved.

**Recommendation**  Export a preview built from the latest text. Keep the original editor open with its unsaved state, or require an explicit decision about the source before changing documents.

## 06 · A failed PNG export deletes the existing destination

**CLI** · [src-tauri/src/convert.rs:217-240](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/convert.rs#L217-L240)

As an unprivileged user in a writable directory, create a disposable `cannot.png` and set its mode to `0444`. Run `convert abc.pdf --pages 2 -o cannot.png --json`. It exited 1 with permission denied and the original PNG was gone. The exporter records the destination before the write succeeds, then removes every recorded path on failure.

**Recommendation**  Stage images under unique temporary names. Remove only files created by this operation and verify that an unsuccessful export leaves pre-existing outputs byte-for-byte intact.

## 07 · Saving a separate PDF removes a pre-existing file beside the input

**CLI** · [src-tauri/src/engine/mod.rs:1820-1822](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/engine/mod.rs#L1820-L1822), [L1890-1896](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/engine/mod.rs#L1890-L1896), [L1945-1951](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/engine/mod.rs#L1945-L1951), [L2597-2601](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/engine/mod.rs#L2597-L2601)

Place a disposable marker named `abc.pdf.paginaut-tmp` beside `abc.pdf`. Run `pages abc.pdf --pages 1 -o different.pdf`. The output was valid, but the marker disappeared. The engine calculates a temporary path from the input and removes it even when the write used a different location. A copy retained after an earlier save failure can have this name.

**Recommendation**  Create temporary files exclusively with unique names. Track which files this operation owns and condition cleanup on that ownership. Test with a pre-existing recovery copy.

## 08 · Splitting by bookmarks can send two parts to one output path

**UI** · [src/ui/PagesUI.tsx:627-640](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/PagesUI.tsx#L627-L640), [L656-671](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/PagesUI.tsx#L656-L671) · [src-tauri/src/engine/mod.rs:2113-2120](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/engine/mod.rs#L2113-L2120), [L2135-2145](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/engine/mod.rs#L2135-L2145), [L2597-2601](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/engine/mod.rs#L2597-L2601)

Split a three-page `fixture.pdf` by top-level bookmarks `A`, `A`, `A (2)` on consecutive pages. Even in an empty destination, the preview and `save_parts` request both used `fixture - A (2).pdf` for pages 2 and 3. The engine writes the parts sequentially, so the later part can replace the earlier one. The test captured the request before disk writes.

**Recommendation**  Reserve every final name, including generated suffixes, and keep incrementing until unused. Reject duplicate destinations in the engine before writing any part.

## 09 · Mark all can redact matches for a previous query

**UI** · [src/ui/RedactPane.tsx:40-63](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/RedactPane.tsx#L40-L63), [L147-162](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/RedactPane.tsx#L147-L162), [L181-189](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/RedactPane.tsx#L181-L189) · [src/redact.ts:161-165](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/redact.ts#L161-L165)

Find `match` in the redaction pane. Change the input to `different` without running Find again. The old count and Mark all button remained active. Clicking it sent `redact_mark` with the original word’s coordinates. Applying the marks later could remove the wrong text and leave the intended text visible. The test stopped at marking.

**Recommendation**  Bind results to the document revision, query and options. Invalidate results and pending responses on change, and disable marking until a matching search finishes.

## 10 · Office conversion can return a different document on Linux

**CLI + stub** · [src-tauri/src/office/mod.rs:180-194](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/office/mod.rs#L180-L194), [L204-213](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/office/mod.rs#L204-L213) · [src-tauri/src/cli.rs:592-603](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L592-L603)

On a case-sensitive filesystem, create distinct `Report.docx` and `report.docx` with the same size and modification time. Convert each to PDF in separate processes sharing the cache. A stand-in for LibreOffice was set to return one and three pages respectively. It was called once and both PDFs had one page. Changing only the second timestamp yielded three pages. The cache key lowercases the source path.

**Recommendation**  Preserve case where filenames are case-sensitive. Test case-distinct paths with identical size and timestamp, including a repeat conversion that should hit the cache.

## 11 · Repair reports the requested page count even when pages were omitted

**CLI** · [src-tauri/src/cli.rs:271-286](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L271-L286), [L555-576](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L555-L576) · [src-tauri/src/engine/mod.rs:1860-1863](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/engine/mod.rs#L1860-L1863), [L1952-1957](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/engine/mod.rs#L1952-L1957) · [tools/make-test-files.mjs:80-85](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/tools/make-test-files.mjs#L80-L85) · [src/pages.ts:381-389](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/pages.ts#L381-L389)

Run `npm run test-pdfs` and `node tools/make-test-files.mjs`, then `repair testfiles/broken.pdf -o fixed.pdf --json`. The release reported success and 1,000 pages. PyMuPDF and pypdf both counted 756 pages in the output, ending on Page 756. The fixture is deliberately damaged and recovery can vary. The defect is the unqualified success report. The CLI discards the reopened document’s information and prints `order.len()`.

**Recommendation**  Use the reopened page count in JSON and text. Report how many pages were omitted and flag partial recovery so batch callers can detect it. The desktop save path already compares the counts.

## 12 · A failed in-place replacement can still produce CLI success

**Source** · [src-tauri/src/cli.rs:281-286](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L281-L286) · [src-tauri/src/engine/mod.rs:1908-1929](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/engine/mod.rs#L1908-L1929) · [src/pages.ts:416-420](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/pages.ts#L416-L420)

For an in-place rewrite such as `repair abc.pdf -o abc.pdf`, the engine can write a recovery copy but fail to copy it back to the original. That branch returns `Ok(info)` with `info.not_saved` set. The CLI discards the value and reports the original path as saved. The desktop checks this field. This specific filesystem failure was traced in source only.

**Recommendation**  Inject a failure into the final copy of an in-place repair. Require a nonzero exit, the recovery path in the diagnostic, and preservation of the recovery file.

## 13 · Read and Book search can freeze on a zero-width regular expression

**Module** · [src/reflow/find.ts:24-43](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/reflow/find.ts#L24-L43) · [src/actions.ts:123-137](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/actions.ts#L123-L137)

Search a reflow text block beginning with `😀` using regex `^`. In an isolated Node 24 process, `searchFlow` did not return within one second. The same test on `abcd` returned immediately. For an empty match the loop increments the UTF-16 offset by one. That lands inside the emoji, where Unicode matching can return the same position again. The hit limit counts only nonempty matches.

**Recommendation**  Use an iterator that handles empty matches or advance by a complete Unicode code point. Assert termination with an emoji at the start and in the middle of a block.

## 14 · A failed Markdown conversion overwrites an existing picture

**CLI** · [src-tauri/src/markdown.rs:103-108](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/markdown.rs#L103-L108), [L127-136](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/markdown.rs#L127-L136), [L150-152](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/markdown.rs#L150-L152)

Use a PDF containing one picture. Put a five-byte marker at `photo_files/picture-1.png` and make a disposable existing `photo.md` read-only in a writable folder. As an unprivileged user, run `convert photo.pdf -o photo.md`. It failed, yet the marker became a 486-byte PNG. The exporter writes pictures before attempting the main Markdown file.

**Recommendation**  Stage the Markdown and pictures first. Resolve existing asset names and roll back any partial replacement if publishing the set fails. Verify existing files retain their exact bytes.

# Medium priority

## 15 · Repeating a PDF page creates linked copies

**CLI** · [src-tauri/src/cli.rs:215-233](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L215-L233), [L447-454](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L447-L454) · [src-tauri/native/paginaut.c:2278-2308](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/native/paginaut.c#L2278-L2308)

Run `pages abc.pdf --pages 3,3,2 -o dup.pdf`, then `rotate dup.pdf --pages 1 --angle 90 -o turned.pdf`. Both copies of page 3 rotated. Their PDF object numbers were `[5,5,4]` and the final rotations were `[90,90,0]`. Passing repeated indices straight to page rearrangement reuses the same page object.

**Recommendation**  Give repeated pages independent page dictionaries or explicitly reject repeats. After rotating only the first copy the rotations should be `[90,0,0]`.

## 16 · Empty page and split selections succeed with surprising output

**CLI** · [src-tauri/src/cli.rs:198-202](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L198-L202), [L447-461](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L447-L461), [L469-477](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L469-L477) · [docs/CLI.md:73-77](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/docs/CLI.md#L73-L77)

Run `pages abc.pdf --pages "" -o empty.pdf --json`. The required option was present but empty, and all three pages were copied. Conversely, `split abc.pdf --parts ";" -o none --json` discarded the empty groups and returned success with `files: []`. A script with an empty selection can export the whole document or silently produce nothing.

**Recommendation**  Distinguish omitted optional selections from explicit blank values. Reject empty required selections and zero split groups with exit code 2 before creating output.

## 17 · AppImage resolves relative filenames inside the bundle

**CLI** · [src-tauri/src/main.rs:4-7](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/main.rs#L4-L7) · [src-tauri/src/cli.rs:193-195](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L193-L195), [L240-244](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L240-L244), [L638-645](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L638-L645) · [docs/CLI.md:14](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/docs/CLI.md#L14) · [docs/LINUX.md:29-39](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/docs/LINUX.md#L29-L39)

On Debian 13, from the directory containing `abc.pdf`, use `./Paginaut.AppImage --appimage-extract-and-run --cli info abc.pdf --json` with the release renamed as shown. It could not find the file. An absolute input worked. With absolute input and `-o relative.pdf`, the pages command reported a path under `appimage_extracted_…/usr/` and the caller’s directory had no output. An extracted AppRun also wrote under `usr/`.

**Recommendation**  Preserve the caller’s working directory in the AppImage launcher or restore it before parsing paths. Test both relative input and output. Absolute paths worked around this in the tested launch mode.

## 18 · A size-based split keeps stale page groups after deletion

**UI** · [src/ui/PagesUI.tsx:593-603](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/PagesUI.tsx#L593-L603), [L642-646](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/PagesUI.tsx#L642-L646), [L668-670](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/PagesUI.tsx#L668-L670) · [src-tauri/src/engine/mod.rs:482-484](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/engine/mod.rs#L482-L484)

Choose By file size and wait for a three-page plan. Move focus outside the input and delete page 1. No new size request was issued. The preview read `pages NaN, 1-2` and the save request contained `pages: [null,1,2]`. Rust expects integer indices. The plan still addressed three original positions after the order shrank.

**Recommendation**  Invalidate the plan on document or order changes. Ignore late plans for older revisions and block saving until every index maps to a current page.

## 19 · An incomplete Aadhaar check is shown as “Nothing found”

**UI** · [src/redact.ts:111-117](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/redact.ts#L111-L117), [L145-158](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/redact.ts#L145-L158) · [src/ui/RedactPane.tsx:44-49](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/RedactPane.tsx#L44-L49), [L181-185](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/RedactPane.tsx#L181-L185)

Run the Aadhaar preset with one candidate match and simulate an `area_texts` failure for that page. The UI said “Nothing found”. The error handler substitutes an empty list, so checksum filtering removes candidates that could never be checked. A person reviewing the PDF cannot distinguish a clean result from an incomplete check.

**Recommendation**  Track verification failures separately. Identify unchecked pages, offer a retry and keep the warning visible even when zero candidates pass.

## 20 · Find counts deleted pages and navigates in the old page order

**Module** · [src/search.ts:128-150](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/search.ts#L128-L150), [L166-172](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/search.ts#L166-L172) · [src/render/Viewer.ts:824-828](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/render/Viewer.ts#L824-L828) · [src-tauri/src/engine/mod.rs:2459-2482](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/engine/mod.rs#L2459-L2482)

Delete page 2 of three without saving. Search for text unique to page 2. With visible order `[0,2]`, Find reported one hit on source index 1, which the viewer could not reveal. With page 3 moved first and matches on pages 1 and 3, the first hit was still source index 0. Search uses original page indices for counting, ordering and the start position.

**Recommendation**  Translate between visible and source page indices. Ignore removed pages before counting and navigate in the current order. Test forward and backward search before saving.

## 21 · Find leaves a stale highlight when the new query has no matches

**UI** · [src/search.ts:114-134](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/search.ts#L114-L134), [L153-172](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/search.ts#L153-L172) · [src/ui/Overlays.tsx:144-163](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/Overlays.tsx#L144-L163)

Find `match` and replace the query directly with `missing` without clearing the input first. After the second search finished, the bar said “No matches” but the original `.mark-hit.active` was still in the document. The viewer receives replacement highlights on hit events, and a zero-result search sends none.

**Recommendation**  Clear viewer highlights when replacing a query and synchronize them on completion, including zero hits and errors.

## 22 · Whole-word search misses standalone non-ASCII words in Read and Book

**Module** · [src/reflow/find.ts:24-28](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/reflow/find.ts#L24-L28) · [src/ui/Overlays.tsx:109-114](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/Overlays.tsx#L109-L114)

Search individual blocks containing only `café`, `東京` or `привет` with Whole word enabled. Each returned zero hits for its exact text. `hello` returned one. JavaScript’s `\b` word boundary treats many letters outside ASCII as non-word characters even with the Unicode flag.

**Recommendation**  Use Unicode-aware boundary checks or a word segmenter. Cover accented, Cyrillic and CJK text, combining marks, punctuation and genuine substrings.

## 23 · Closing Compare during loading leaves a document open

**UI** · [src/compare.ts:60-63](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/compare.ts#L60-L63), [L78-91](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/compare.ts#L78-L91), [L120-126](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/compare.ts#L120-L126), [L187-195](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/compare.ts#L187-L195)

Delay the first `open_document`, close Compare, then complete the request with document 99. The UI requested `page_sizes` for 99 and never sent a matching close in that session. Cleanup ran while the list of owned documents was still empty. A late open then registered itself with the shared list.

**Recommendation**  Check the comparison generation as soon as each open resolves. Close stale handles immediately and keep ownership per comparison. Verify each successful open is closed exactly once.

## 24 · A preview finishing after a Markdown tab closes leaks its document

**Module** · [src/markdown.ts:85-98](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/markdown.ts#L85-L98), [L138-146](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/markdown.ts#L138-L146) · [src-tauri/src/engine/mod.rs:1656-1680](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/engine/mod.rs#L1656-L1680)

Let a Markdown preview start, close the tab and discard changes, then resolve the preview. The old document (12) received two close calls. The new one (234) was assigned to the detached tab and never released. Removing the source and clearing a timer does not invalidate a request already in flight.

**Recommendation**  Invalidate the generation when removing the source. Before adopting a preview, verify that the tab and source still match. Close an unclaimed preview immediately.

## 25 · Android merges reading history for unrelated files named scan.pdf

**Module** · [src/mobile/records.ts:103-125](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/mobile/records.ts#L103-L125) · [src/mobile/open.ts:89-105](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/mobile/open.ts#L89-L105)

Open two different five-page files named `scan.pdf`, both with blank titles, distinct URIs and different known fingerprints. Bookmark page 3 in the first. The second received the same record ID and bookmark, leaving only one record. The fallback on name, title and page count runs even when stronger identifiers disagree.

**Recommendation**  Keep separate records when both known fingerprints and locations differ. Test this alongside a genuine edit at the same URI and a renamed copy with the same fingerprint.

## 26 · Android sharing fails for external files opened from the all-files shelf

**Source** · [src-tauri/gen/android/app/src/main/java/app/paginaut/reader/PaginautPlugin.kt:376-382](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/gen/android/app/src/main/java/app/paginaut/reader/PaginautPlugin.kt#L376-L382), [L809-823](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/gen/android/app/src/main/java/app/paginaut/reader/PaginautPlugin.kt#L809-L823), [L916-927](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/gen/android/app/src/main/java/app/paginaut/reader/PaginautPlugin.kt#L916-L927) · [src-tauri/gen/android/app/src/main/res/xml/file_paths.xml:3-6](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/gen/android/app/src/main/res/xml/file_paths.xml#L3-L6) · [src/mobile/Sheets.tsx:423-427](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/mobile/Sheets.tsx#L423-L427)

With all-files access, the scanner records an ordinary external file such as a PDF in Downloads using a `file` URI. Opening it returns its external path without registering a direct content URI. Share passes that path to FileProvider, whose configured roots cover only the documents and report cache folders. This reaches the “This file can’t be shared” rejection.

**Recommendation**  Share a read-only content URI from a supported provider or a temporary copy in the allowed cache. Test a shelf-discovered PDF and a picker-opened PDF on a device.

## 27 · The Linux Stop button cannot cancel print preparation

**Source** · [src/ui/PrintBar.tsx:9-21](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/PrintBar.tsx#L9-L21) · [src-tauri/src/desk.rs:1874-1906](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/desk.rs#L1874-L1906), [L1913-1916](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/desk.rs#L1913-L1916) · [src-tauri/src/print_linux.rs:93-101](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/print_linux.rs#L93-L101)

Start a large Linux print job and press Stop while the temporary PDF is being prepared. The UI exposes the button after `Started`. The handler sets `PRINT_STOP`, but the Linux path proceeds from PDF creation to sending the job without reading it. The job can still reach the printer.

**Recommendation**  Check for cancellation during preparation and before submission. Delete the temporary file on cancellation, and disable Stop once the app can no longer cancel the job.

## 28 · The reported image resolution can differ from the actual resolution

**CLI** · [src-tauri/src/cli.rs:183-189](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L183-L189), [L423-431](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L423-L431) · [src-tauri/src/engine/mod.rs:902-911](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/engine/mod.rs#L902-L911) · [src-tauri/src/convert.rs:194-195](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/convert.rs#L194-L195)

On a 216 × 288 point page, run `render abc.pdf --pages 1 --dpi 12 -o low.png --json`. It reported 12 DPI, but the image measured 108 × 144 pixels (36 DPI) instead of 36 × 48. At 720 DPI, render produced 2160 × 2880 while convert produced 1800 × 2400. The CLI accepts 10–1200, the image engine floors at 36 and convert caps at 600.

**Recommendation**  Keep the validation limits consistent with the chosen operation or explicitly report effective DPI. Test both image dimensions and metadata at the limits.

## 29 · Merge uses the wrong exit code for password failures

**CLI** · [src-tauri/src/cli.rs:101-107](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L101-L107), [L442-444](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L442-L444) · [src-tauri/src/engine/mod.rs:2219-2223](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/engine/mod.rs#L2219-L2223) · [docs/CLI.md:73-77](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/docs/CLI.md#L73-L77)

Create `locked.pdf` with `protect one.pdf --open-password reader -o locked.pdf`. Run `merge abc.pdf locked.pdf -o merged.pdf --json` without a password and with an incorrect one. Both returned exit 1 and error `failed`, exposing internal `PASSWORD:` or `WRONG_PASSWORD:` prefixes. The documented result is exit 3 with `password`, which `info locked.pdf --json` returned correctly.

**Recommendation**  Translate password failures at the merge boundary using the same mapping as open. Assert the exit code and JSON for missing, incorrect and correct passwords.

## 30 · Repeating a table page creates duplicate Excel worksheet names

**CLI** · [src-tauri/src/cli.rs:605-611](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L605-L611) · [src-tauri/src/convert.rs:93-94](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/convert.rs#L93-L94), [L137-154](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/convert.rs#L137-L154) · [src-tauri/src/engine/table.rs:134-138](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/engine/table.rs#L134-L138)

Use a one-page PDF containing a single ruled table and run `convert table.pdf --pages 1,1 -o table.xlsx`. The command reported two tables. Inside the XLSX archive, `xl/workbook.xml` contained sheets with IDs 1 and 2 both named `Page 1`. Excel requires unique worksheet names. The check inspected the XML directly.

**Recommendation**  Allocate unique case-insensitive sheet names after cleaning and truncation. Include repeated pages with multiple tables in the workbook test.

## 31 · The Linux shelf omits books with case-distinct names

**Source** · [src/shelf.ts:61-66](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/shelf.ts#L61-L66) · [src-tauri/src/shelf.rs:78-86](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/shelf.rs#L78-L86), [L99-110](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/shelf.rs#L99-L110)

On a case-sensitive volume, place different books at `Book.epub` and `book.epub` in one scanned folder. The Rust scanner lowercases each path and drops the second one before checking contents. The folder picker likewise refuses a second folder differing only in case.

**Recommendation**  Use filesystem-appropriate path comparison in both layers. Keep content fingerprinting as the separate check for actual duplicate books.

# Low priority

## 32 · Rendering a repeated page lists the same output file twice

**CLI** · [src-tauri/src/cli.rs:388-391](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L388-L391), [L423-431](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src-tauri/src/cli.rs#L423-L431)

Run `render abc.pdf --pages 2,2 -o twice --json`. The result listed `twice/abc-002.png` twice, while the directory contained a single image. Filenames are based entirely on the source page number, so the second write reuses the first path.

**Recommendation**  Give repeated occurrences distinct filenames or explicitly reject duplicate page requests. Verify the number of distinct output paths matches the number reported.

## 33 · Closing Find can still trigger a jump in Read mode

**UI** · [src/actions.ts:123-137](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/actions.ts#L123-L137), [L152-160](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/actions.ts#L152-L160) · [src/ui/Overlays.tsx:159-167](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/Overlays.tsx#L159-L167)

Start a reflow search and close Find within the 140 ms typing delay. A simulated reflow view recorded a clear, then one new highlight and a jump after closure. The close handler clears the current results but leaves the delayed callback scheduled.

**Recommendation**  Keep a timer per tab. Cancel it on close or view changes, and verify the captured view is still active before displaying hits.

## 34 · Moving an edited tab to another window restores the wrong total

**Module** · [src/windows.ts:68-76](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/windows.ts#L68-L76), [L104-108](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/windows.ts#L104-L108) · [src/pages.ts:28-32](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/pages.ts#L28-L32) · [src/ui/Toolbar.tsx:653](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/Toolbar.tsx#L653)

Delete the middle page of a three-page PDF and transfer the unsaved tab to a new window. Before transfer the count was 2 and the order was `[0,2]`. Calling `attachTab` with the transferred state restored a count of 3 for the same two visible pages. The toolbar reads this count.

**Recommendation**  Initialize the transferred count from `d.edits.order.length`. Assert that the toolbar, navigation limits and Undo agree with the visible page count after a move.

## 35 · Recent files retain the first open time after reopening

**Module** · [src/store.ts:208-213](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/store.ts#L208-L213), [L506-514](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/store.ts#L506-L514) · [src/ui/Home.tsx:122-125](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/ui/Home.tsx#L122-L125) · [src/shelf.ts:149-155](https://github.com/adityapahurkar9/paginaut/blob/ac540f7ef5a0f8958c20c30fa3b42498ffe6d455/src/shelf.ts#L149-L155)

Reopen a file that already has a Recent entry. `rememberFile` initializes a fresh timestamp and then spreads the previous entry over it. Seeding `opened` with 1 and calling the same update as the open path left it at 1. The item moves to the top while Home still displays the earlier age.

**Recommendation**  Set the timestamp explicitly on a genuine open after merging the previous entry. Preserve it for view-only updates. Test reopening the same file on different days.

# Review scope and limits

Reviewed the 460-file repository by mapping its components and tracing first-party behavior across desktop and mobile interfaces, the Rust engine and CLI, native PDF operations, Android integration, packaging and test tools. The review focused on workflows and error paths. It did not inspect every line of vendored dependencies, generated files or assets.

**Checks completed**

- `npm run typecheck`, `npm run build`, `node build.mjs --prod` and `node build.mjs --mobile --prod` passed.

- Generated the repository’s text, scan, form, outline, damaged PDF, EPUB, comic and image fixtures. `npm run test-pdfs` generates samples. It does not assert correctness.

- Checked release outputs with PyMuPDF, pypdf, Pillow and direct inspection of ZIP/XML contents. Controls included ordinary PDF reorder, successful password handling, form flattening and opening EPUB and CBZ files.

**Limits**

The native binaries were not rebuilt locally. Cargo and required native build inputs were unavailable. Release CLI checks used the [published Linux build](https://github.com/adityapahurkar9/paginaut/releases/tag/v0.9.19) on Debian 13. I did not run the Windows desktop, an Android device, a physical printer or an installed Office suite. No source changes or fixes are included.

AppImage SHA-256 verified against the release digest · `a35aa0aebfd1759cc9276928904d528a5166840b0f328393ed3e672c79a7cfce`.
