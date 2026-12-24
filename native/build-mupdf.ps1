# Builds MuPDF's static libraries (Release, x64) with MSBuild.
# Source: MuPDF 1.28.7 (mupdf-1.28.7-source from mupdf.com/releases) unpacked into
# native/mupdf; it isn't kept in the repository.
# Output: native/mupdf/platform/win32/x64/Release/*.lib
#
# - TOFU_CJK leaves out the large Chinese/Japanese/Korean fallback fonts
#   (they become an optional download); Noto fonts for Indic and other
#   scripts stay in.
# - Whole-program optimisation is off so linking the app stays fast.
param([switch]$Clean)

$ErrorActionPreference = "Stop"
$root = Join-Path $PSScriptRoot "mupdf"
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$msbuild = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -find "MSBuild\**\Bin\amd64\MSBuild.exe" | Select-Object -First 1
if (-not $msbuild) { throw "MSBuild not found. Install Visual Studio Build Tools with the C++ workload." }

# MSVC 17.10+ no longer treats NAN as a compile-time constant in C.
$geometry = Join-Path $root "source\fitz\geometry.c"
$src = Get-Content $geometry -Raw
# Only the constant NAN, in capitals: -replace ignores case, and would turn isnan( into is(0.0/0.0)( as well.
if ($src -cmatch "\{NAN, NAN\}") { Set-Content $geometry ($src -creplace "NAN", "(0.0/0.0)") -NoNewline }

# Saving a gray or RGB picture with an ICC profile as JPEG converted it to RGB, while the
# image rewriter (Reduce file size) kept the gray colour space: scans came out garbled.
# Only convert what JPEG can't hold, as fz_write_pixmap_as_jpeg itself checks.
$jpeg = Join-Path $root "source\fitz\output-jpeg.c"
$src = Get-Content $jpeg -Raw
$old = "pix->colorspace != fz_device_gray(ctx) && pix->colorspace != fz_device_rgb(ctx) && pix->colorspace != fz_device_cmyk(ctx)"
$new = "!fz_colorspace_is_gray(ctx, pix->colorspace) && !fz_colorspace_is_rgb(ctx, pix->colorspace) && !fz_colorspace_is_cmyk(ctx, pix->colorspace)"
if ($src.Contains($old)) { Set-Content $jpeg $src.Replace($old, $new) -NoNewline }

# pdf_add_embedded_file begins a journal operation and, when it succeeds, never ends it:
# after attaching a file, undo refused to work ("Can't undo/redo during an operation").
$link = Join-Path $root "source\pdf\pdf-link.c"
$src = Get-Content $link -Raw
$old = "		filespec = pdf_add_filespec(ctx, doc, filename, file);`n	}`n	fz_always(ctx)`n		pdf_drop_obj(ctx, file);"
$new = "		filespec = pdf_add_filespec(ctx, doc, filename, file);`n		pdf_end_operation(ctx, doc);`n	}`n	fz_always(ctx)`n		pdf_drop_obj(ctx, file);"
if ($src.Contains($old)) { Set-Content $link $src.Replace($old, $new) -NoNewline }
elseif (-not $src.Contains($new)) { Write-Warning "pdf-link.c changed: check pdf_add_embedded_file still ends its operation" }

# The Markdown reader doesn't ask for the file's folder (the HTML one does), so pictures a .md file links to
# never load ("[image]" instead).
$md = Join-Path $root "source\html\md.c"
$src = Get-Content $md -Raw
$old = "	md_mimetypes,`n	md_recognize_doc_content`n};"
$new = "	md_mimetypes,`n	md_recognize_doc_content,`n	1`n};"
if ($src.Contains($old)) { Set-Content $md $src.Replace($old, $new) -NoNewline }
elseif (-not $src.Contains($new)) { Write-Warning "md.c changed: check the Markdown handler still asks for its folder (wants_dir)" }

# The PDF writer device drops marked text (ActualText, Alt): text shaped from several letters into one glyph
# (Indic conjuncts, Arabic forms) that Paginaut stamps or edits in copied and searched as blanks, since a PDF
# font's ToUnicode maps single glyphs. Written as a /Span now; paginaut.c wraps such text in ActualText.
$dev = Join-Path $root "source\pdf\pdf-device.c"
$src = Get-Content $dev -Raw
if (-not $src.Contains("pdf_dev_begin_metatext")) {
  $fns = @'
/* Paginaut: marked text as a /Span, so glyphs shaped from several letters copy and search as the letters. */
static void
pdf_dev_begin_metatext(fz_context *ctx, fz_device *dev, fz_metatext meta, const char *text)
{
	pdf_device *pdev = (pdf_device*)dev;
	gstate *gs;
	const char *key = meta == FZ_METATEXT_ACTUALTEXT ? "ActualText" : meta == FZ_METATEXT_ABBREVIATION ? "E" : "Alt";
	pdf_dev_end_text(ctx, pdev);
	gs = CURRENT_GSTATE(pdev);
	fz_append_printf(ctx, gs->buf, "/Span <</%s <FEFF", key);
	while (text && *text)
	{
		int c;
		text += fz_chartorune(&c, text);
		if (c >= 0x10000)
		{
			c -= 0x10000;
			fz_append_printf(ctx, gs->buf, "%04X%04X", 0xD800 + (c >> 10), 0xDC00 + (c & 0x3FF));
		}
		else
			fz_append_printf(ctx, gs->buf, "%04X", c);
	}
	fz_append_string(ctx, gs->buf, ">>> BDC\n");
}

static void
pdf_dev_end_metatext(fz_context *ctx, fz_device *dev)
{
	pdf_device *pdev = (pdf_device*)dev;
	pdf_dev_end_text(ctx, pdev);
	fz_append_string(ctx, CURRENT_GSTATE(pdev)->buf, "EMC\n");
}

'@
  $at = "fz_device *pdf_new_pdf_device(fz_context *ctx"
  $reg = "`tdev->super.end_tile = pdf_dev_end_tile;"
  if (-not ($src.Contains($at) -and $src.Contains($reg))) { throw "pdf-device.c changed: the ActualText patch needs a new place" }
  $src = $src.Replace($at, $fns + $at).Replace($reg, $reg + "`n`tdev->super.begin_metatext = pdf_dev_begin_metatext;`n`tdev->super.end_metatext = pdf_dev_end_metatext;")
  Set-Content $dev $src -NoNewline
}

# Text extraction counts what's left of an ActualText in bytes where it means letters: with letters beyond
# ASCII (Devanagari takes 3 bytes each) the end of the replacement came out twice ("क्रमांकमांक").
$stext = Join-Path $root "source\fitz\stext-device.c"
$src = Get-Content $stext -Raw
$old = "flush_actualtext(ctx, dev, actualtext, i, i + (int)strlen(actualtext) - (span->len - end));"
$new = "flush_actualtext(ctx, dev, actualtext, i, i + (int)fz_utflen(actualtext) - (span->len - end));"
if ($src.Contains($old)) { Set-Content $stext $src.Replace($old, $new) -NoNewline }
elseif (-not $src.Contains($new)) { Write-Warning "stext-device.c changed: check ActualText is still counted in letters" }

# Judging the changes after a signature marks objects in a table as long as the file's own list of them, by numbers
# taken from references that can point past its end: a signed file could write outside the table (and crash the app).
# Such a mark now goes nowhere, except one for a change that isn't allowed, which counts against the signature still.
$xref = Join-Path $root "source\pdf\pdf-xref.c"
$src = Get-Content $xref -Raw
if (-not $src.Contains("mark_change(")) {
  $at = "} pdf_changes;`n"
  $writes = [regex]"changes->obj_changes\[(pdf_to_num\(ctx, nobj\)|obj_num|acroform_num)\] \|= (\w+);"
  if (-not $src.Contains($at) -or $writes.Matches($src).Count -ne 12) { throw "pdf-xref.c changed: the pdf_changes patch needs another look" }
  $fn = "`n/* Paginaut: marks object num, which can be one the file doesn't have. */`nstatic void`nmark_change(pdf_changes *changes, int num, int flag)`n{`n" +
    "`tif (num >= 0 && num < changes->num_obj)`n`t`tchanges->obj_changes[num] |= flag;`n" +
    "`telse if (flag == FIELD_CHANGE_INVALID && changes->num_obj > 1)`n`t`tchanges->obj_changes[1] |= flag;`n}`n"
  $src = $writes.Replace($src, 'mark_change(changes, $1, $2);').Replace($at, $at + $fn)
  Set-Content $xref $src -NoNewline
}

# A document's form scripts keep the context of the thread that turned them on: in the script state, for its memory, and
# for its console. Paginaut has a context per thread, freed when the thread ends: the next script then used freed memory
# (the app crashed with a form open). All three now go through the script state, which takes the caller's context each
# time scripts are run or dropped.
$js = Join-Path $root "source\pdf\pdf-js.c"
$form = Join-Path $root "source\pdf\pdf-form.c"
$src = Get-Content $js -Raw
if (-not $src.Contains("pdf_js_rebind(")) {
  $f = Get-Content $form -Raw
  $edits = @(
    @("`treturn fz_realloc_no_throw(actx, ptr, n);", "`treturn fz_realloc_no_throw(((pdf_js *)actx)->ctx, ptr, n);"),
    @("js_newstate(pdf_js_alloc, ctx, 0);", "js_newstate(pdf_js_alloc, js, 0);"),
    @("js->console_user = js->ctx;", "js->console_user = js;"),
    @("`tfz_context *ctx = user;`n`tfz_write_string(ctx, fz_stddbg(ctx), `"--- clear console ---\n`");", "`tfz_context *ctx = ((pdf_js *)user)->ctx;`n`tfz_write_string(ctx, fz_stddbg(ctx), `"--- clear console ---\n`");"),
    @("`tfz_context *ctx = user;`n`tfz_write_string(ctx, fz_stddbg(ctx), message);", "`tfz_context *ctx = ((pdf_js *)user)->ctx;`n`tfz_write_string(ctx, fz_stddbg(ctx), message);"),
    @("`tif (js)`n`t{`n`t`tif (js->console && js->console->drop)", "`tif (js)`n`t{`n`t`tjs->ctx = ctx;`n`t`tif (js->console && js->console->drop)"),
    @("void pdf_enable_js(fz_context *ctx, pdf_document *doc)`n{`n`tif (!doc->js)", "/* Paginaut: the document's scripts, run with the caller's context from now on. */`npdf_js *pdf_js_rebind(fz_context *ctx, pdf_document *doc)`n{`n`tif (doc->js)`n`t`tdoc->js->ctx = ctx;`n`treturn doc->js;`n}`n`nvoid pdf_enable_js(fz_context *ctx, pdf_document *doc)`n{`n`tif (!doc->js)")
  )
  foreach ($e in $edits) {
    if (($src.Length - $src.Replace($e[0], "").Length) -ne $e[0].Length) { throw "pdf-js.c changed: the script context patch needs another look ($($e[0]))" }
    $src = $src.Replace($e[0], $e[1])
  }
  $uses = [regex]"pdf_js \*js = doc->js;"
  $run = "pdf_js_execute(doc->js, buf, code, NULL);"
  $at = "static void pdf_execute_js_action("
  if ($uses.Matches($f).Count -ne 4 -or [regex]::Matches($f, "doc->js\b").Count -ne 7 -or -not $f.Contains($run) -or -not $f.Contains($at)) { throw "pdf-form.c changed: the script context patch needs another look" }
  $f = $uses.Replace($f, "pdf_js *js = pdf_js_rebind(ctx, doc);").Replace($run, "pdf_js_execute(pdf_js_rebind(ctx, doc), buf, code, NULL);")
  # (Declared where the first use is; the rest come after it.)
  $f = $f.Replace($at, "pdf_js *pdf_js_rebind(fz_context *ctx, pdf_document *doc);`n`n" + $at)
  Set-Content $form $f -NoNewline
  Set-Content $js $src -NoNewline
}

# What a script left in `event` was read outside any try: one that makes that throw (a getter on event.value) reached
# MuJS's abort(), and a PDF could close the app by being shown. A result that can't be read now counts as no script.
$src = Get-Content $js -Raw
if (-not $src.Contains("event_get(")) {
  $f = Get-Content $form -Raw
  $from = $src.IndexOf("void pdf_js_event_init(pdf_js *js,")
  $to = $src.IndexOf("void pdf_js_execute(pdf_js *js,")
  $calc = "if (strcmp(old_value, new_value))"
  $sum = if ($from -ge 0 -and $to -gt $from) {
    $sha = [Security.Cryptography.SHA256]::Create()
    [BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::ASCII.GetBytes($src.Substring($from, $to - $from)))).Replace("-", "")
  }
  if ($sum -ne "C148F31833CC3C40702C926F4CE30F022DC5F2DB9E4A437E3D73AED229E8135C" -or -not $f.Contains($calc)) { throw "pdf-js.c changed: the script event patch needs another look" }
  $fns = @'
/* Paginaut: pushes a property of the event object; 0 (and nothing pushed) if a script made it throw. */
static int event_get(js_State *J, const char *name)
{
	if (js_try(J))
	{
		js_pop(J, 1);
		return 0;
	}
	js_getglobal(J, "event");
	js_getproperty(J, -1, name);
	js_endtry(J);
	js_rot2(J);
	js_pop(J, 1);
	return 1;
}

static int event_get_boolean(js_State *J, const char *name, int def)
{
	if (event_get(J, name))
	{
		def = js_tryboolean(J, -1, def);
		js_pop(J, 1);
	}
	return def;
}

static int event_get_integer(js_State *J, const char *name, int def)
{
	if (event_get(J, name))
	{
		def = js_tryinteger(J, -1, def);
		js_pop(J, 1);
	}
	return def;
}

/* A copy of the property as text; NULL if it can't be read. */
static char *event_get_string(pdf_js *js, const char *name)
{
	const char *text;
	char *copy = NULL;
	if (event_get(js->imp, name))
	{
		text = js_trystring(js->imp, -1, NULL);
		if (text)
			copy = fz_strdup(js->ctx, text);
		js_pop(js->imp, 1);
	}
	return copy;
}

void pdf_js_event_init(pdf_js *js, pdf_obj *target, const char *value, int willCommit)
{
	js_State *J;
	/* (volatile: changed after setjmp, read after longjmp.) */
	pdf_obj * volatile held = NULL;

	if (!js)
		return;
	J = js->imp;
	if (js_try(J))
	{
		js_pop(J, 1);
		pdf_drop_obj(js->ctx, held);
		return;
	}
	js_getglobal(J, "event");
	{
		js_pushboolean(J, 1);
		js_setproperty(J, -2, "rc");

		js_pushboolean(J, willCommit);
		js_setproperty(J, -2, "willCommit");

		js_getregistry(J, "Field");
		held = pdf_keep_obj(js->ctx, target);
		js_newuserdata(J, "Field", held, field_finalize);
		held = NULL;
		js_setproperty(J, -2, "target");

		js_pushstring(J, value);
		js_setproperty(J, -2, "value");
	}
	js_pop(J, 1);
	js_endtry(J);
}

int pdf_js_event_result(pdf_js *js)
{
	return js ? event_get_boolean(js->imp, "rc", 1) : 1;
}

int pdf_js_event_result_validate(pdf_js *js, char **newtext)
{
	int rc = pdf_js_event_result(js);
	*newtext = js && rc ? event_get_string(js, "value") : NULL;
	return rc;
}

void pdf_js_event_init_keystroke(pdf_js *js, pdf_obj *target, pdf_keystroke_event *evt)
{
	js_State *J;
	if (!js)
		return;
	pdf_js_event_init(js, target, evt->value, evt->willCommit);
	J = js->imp;
	if (js_try(J))
	{
		js_pop(J, 1);
		return;
	}
	js_getglobal(J, "event");
	{
		js_pushstring(J, evt->change);
		js_setproperty(J, -2, "change");
		js_pushnumber(J, evt->selStart);
		js_setproperty(J, -2, "selStart");
		js_pushnumber(J, evt->selEnd);
		js_setproperty(J, -2, "selEnd");
	}
	js_pop(J, 1);
	js_endtry(J);
}

int pdf_js_event_result_keystroke(pdf_js *js, pdf_keystroke_event *evt)
{
	int rc = pdf_js_event_result(js);
	if (js && rc)
	{
		/* (The callers go on with both texts: what was typed stands in for one that can't be read.) */
		evt->newChange = event_get_string(js, "change");
		if (!evt->newChange)
			evt->newChange = fz_strdup(js->ctx, evt->change);
		evt->newValue = event_get_string(js, "value");
		if (!evt->newValue)
			evt->newValue = fz_strdup(js->ctx, evt->value);
		evt->selStart = event_get_integer(js->imp, "selStart", 0);
		evt->selEnd = event_get_integer(js->imp, "selEnd", 0);
	}
	return rc;
}

/* NULL if it can't be read. */
char *pdf_js_event_value(pdf_js *js)
{
	return js ? event_get_string(js, "value") : NULL;
}

'@
  $src = $src.Substring(0, $from) + $fns.Replace("`r`n", "`n") + "`n" + $src.Substring($to)
  $f = $f.Replace($calc, "if (new_value && strcmp(old_value, new_value))")
  Set-Content $form $f -NoNewline
  Set-Content $js $src -NoNewline
}

# Redaction left the words it removed in the hidden copies PDFs keep of their text (ActualText, Alt and the like): of a tag
# whose text went as a whole, of the tags above it, and of tags in the page's own content. They go too now, and so do
# those of pictures and drawings. Also from MuPDF 1.29: letters with a negative advance were never removed.
$filter = Join-Path $root "source\pdf\pdf-op-filter.c"
if (-not (Get-Content $filter -Raw).Contains("pdf_hidden_copies")) {
  # (git from the repository's folder: elsewhere it takes the paths in the patch from the top of whatever it finds.)
  Push-Location (Split-Path $PSScriptRoot)
  try { git -c core.autocrlf=false -c core.eol=lf apply --whitespace=nowarn --directory=native/mupdf native/patches/redact-hidden-copies.patch } finally { Pop-Location }
  if ($LASTEXITCODE -ne 0 -or -not (Get-Content $filter -Raw).Contains("pdf_hidden_copies")) { throw "MuPDF changed: native/patches/redact-hidden-copies.patch needs another look" }
}

$env:CL = "/MP /DTOFU_CJK"
$target = if ($Clean) { "libmupdf:Rebuild" } else { "libmupdf" }
& $msbuild (Join-Path $root "platform\win32\mupdf.sln") "/target:$target" `
  /p:Configuration=Release /p:Platform=x64 /p:PlatformToolset=v143 `
  /p:WholeProgramOptimization=false /m /nologo /verbosity:minimal /nr:false
if ($LASTEXITCODE -ne 0) { throw "MuPDF build failed ($LASTEXITCODE)" }
