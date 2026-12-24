#include "paginaut.h"
#include "ocr.h"
#include <mupdf/fitz.h>
#include <mupdf/pdf.h>
#include <mupdf/ucdn.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdarg.h>
#include <time.h>

/* RAR comic books (cbr.c). */
void po_register_rar(fz_context *ctx);

/* Whether PDF form scripts run (the Android viewer turns them off: it fills in no forms). */
static int g_scripts = 1;
void po_allow_scripts(int on)
{
	g_scripts = on;
}

#ifdef _WIN32
#include <windows.h>
static CRITICAL_SECTION g_locks[FZ_LOCK_MAX];
static void lock_fn(void *u, int i) { (void)u; EnterCriticalSection(&g_locks[i]); }
static void unlock_fn(void *u, int i) { (void)u; LeaveCriticalSection(&g_locks[i]); }
/* MuPDF takes these locks for very short sections (refcounts, the store), so spin
   briefly before sleeping; without a spin count, contention across 16 threads
   made parallel work slower than one thread. */
static void locks_init(void) { for (int i = 0; i < FZ_LOCK_MAX; i++) InitializeCriticalSectionAndSpinCount(&g_locks[i], 4000); }
#else
#include <pthread.h>
static pthread_mutex_t g_locks[FZ_LOCK_MAX];
static void lock_fn(void *u, int i) { (void)u; pthread_mutex_lock(&g_locks[i]); }
static void unlock_fn(void *u, int i) { (void)u; pthread_mutex_unlock(&g_locks[i]); }
static void locks_init(void) { for (int i = 0; i < FZ_LOCK_MAX; i++) pthread_mutex_init(&g_locks[i], NULL); }
#endif

struct fo_ctx
{
	fz_context *ctx;
	char err[512];
};

static fz_context *g_base = NULL;
static fz_locks_context g_locks_ctx = { NULL, lock_fn, unlock_fn };

static void quiet(void *user, const char *msg) { (void)user; (void)msg; }

/* MuPDF's errors go to the app's error log (errlog.rs) once the app has said where; its warnings stay quiet
 * (a damaged file gives hundreds). Set once at start, before any context exists. */
static void (*g_error_log)(const char *msg) = NULL;
void fo_set_error_log(void (*f)(const char *msg)) { g_error_log = f; }
static void logged(void *user, const char *msg)
{
	(void)user;
	if (g_error_log && msg)
		g_error_log(msg);
}

#define CTX (c->ctx)
#define FAIL() snprintf(c->err, sizeof c->err, "%s", fz_caught_message(CTX))

int fo_global_init(size_t store_bytes)
{
	if (g_base)
		return 0;
	locks_init();
	g_base = fz_new_context(NULL, &g_locks_ctx, store_bytes);
	if (!g_base)
		return -1;
	fz_set_warning_callback(g_base, quiet, NULL);
	fz_set_error_callback(g_base, logged, NULL);
	fz_try(g_base)
	{
		fz_register_document_handlers(g_base);
		po_register_rar(g_base);
		fz_disable_icc(g_base);
	}
	fz_catch(g_base)
		return -1;
	return 0;
}

fo_ctx *fo_ctx_new(void)
{
	fo_ctx *c;
	if (!g_base)
		return NULL;
	c = calloc(1, sizeof *c);
	if (!c)
		return NULL;
	c->ctx = fz_clone_context(g_base);
	if (!c->ctx)
	{
		free(c);
		return NULL;
	}
	return c;
}

fo_ctx *fo_ctx_new_private(size_t store_bytes)
{
	fo_ctx *c = calloc(1, sizeof *c);
	if (!c)
		return NULL;
	/* Its own store, but the same locks as every other context: MuPDF keeps some state in globals
	 * guarded by them (HarfBuzz's allocator context, taken under the FreeType lock while HTML is
	 * laid out). With no locks, an e-book laid out here and another on a render thread at the
	 * same time crashed. */
	c->ctx = fz_new_context(NULL, &g_locks_ctx, store_bytes);
	if (!c->ctx)
	{
		free(c);
		return NULL;
	}
	fz_set_warning_callback(c->ctx, quiet, NULL);
	fz_set_error_callback(c->ctx, logged, NULL);
	fz_try(c->ctx)
	{
		fz_register_document_handlers(c->ctx);
		po_register_rar(c->ctx);
		fz_disable_icc(c->ctx);
	}
	fz_catch(c->ctx)
	{
		fz_drop_context(c->ctx);
		free(c);
		return NULL;
	}
	return c;
}

void fo_ctx_drop(fo_ctx *c)
{
	if (!c)
		return;
	fz_drop_context(c->ctx);
	free(c);
}

const char *fo_error(fo_ctx *c) { return c->err; }

void fo_store_shrink(fo_ctx *c, int percent)
{
	if (percent >= 100)
		fz_empty_store(CTX);
	else
		fz_shrink_store(CTX, (unsigned int)(100 - percent));
}

fo_cookie *fo_cookie_new(void) { return (fo_cookie *)calloc(1, sizeof(fz_cookie)); }
void fo_cookie_abort(fo_cookie *k) { if (k) ((volatile fz_cookie *)k)->abort = 1; }
void fo_cookie_drop(fo_cookie *k) { free(k); }

void fo_free(fo_ctx *c, void *p) { fz_free(CTX, p); }

/* Appends the text of the line containing point p (UTF-8) to b. */
static void line_text_at(fz_context *ctx, fz_buffer *b, fz_stext_page *page, fz_point p)
{
	fz_stext_block *block;
	fz_stext_line *line;
	fz_stext_char *ch;
	for (block = page->first_block; block; block = block->next)
	{
		if (block->type != FZ_STEXT_BLOCK_TEXT)
			continue;
		for (line = block->u.t.first_line; line; line = line->next)
		{
			fz_rect r = line->bbox;
			if (p.x < r.x0 - 1 || p.x > r.x1 + 1 || p.y < r.y0 - 1 || p.y > r.y1 + 1)
				continue;
			for (ch = line->first_char; ch; ch = ch->next)
				fz_append_rune(ctx, b, ch->c);
			return;
		}
	}
}

static void put_quad(float *out, fz_quad q, const float b[4]);

/* ---------------------------------------------------------------- JSON helpers */

static void json_str(fz_context *ctx, fz_buffer *b, const char *s)
{
	fz_append_byte(ctx, b, '"');
	for (; s && *s; s++)
	{
		unsigned char ch = (unsigned char)*s;
		if (ch == '"' || ch == '\\')
		{
			fz_append_byte(ctx, b, '\\');
			fz_append_byte(ctx, b, ch);
		}
		else if (ch < 0x20)
			fz_append_printf(ctx, b, "\\u%04x", ch);
		else
			fz_append_byte(ctx, b, ch);
	}
	fz_append_byte(ctx, b, '"');
}

static char *buffer_to_string(fz_context *ctx, fz_buffer *b)
{
	unsigned char *data;
	size_t len = fz_buffer_storage(ctx, b, &data);
	char *s = fz_malloc(ctx, len + 1);
	memcpy(s, data, len);
	s[len] = 0;
	return s;
}

/* ---------------------------------------------------------------- documents */

/* Windows paths longer than MAX_PATH only work in the \\?\ form (absolute,
 * backslashes). Returns a string to free with fz_free. */
static char *os_path(fz_context *ctx, const char *path)
{
	size_t n = strlen(path);
#ifdef _WIN32
	if (n >= 240 && strncmp(path, "\\\\?\\", 4) != 0)
	{
		int unc = (path[0] == '\\' || path[0] == '/') && (path[1] == '\\' || path[1] == '/');
		const char *prefix = unc ? "\\\\?\\UNC\\" : "\\\\?\\";
		const char *rest = unc ? path + 2 : path;
		size_t p = strlen(prefix), m = strlen(rest);
		char *s = fz_malloc(ctx, p + m + 1);
		memcpy(s, prefix, p);
		for (size_t i = 0; i <= m; i++)
			s[p + i] = rest[i] == '/' ? '\\' : rest[i];
		return s;
	}
	/* MuPDF finds a file's folder by its last '/' (fz_dirname): with backslashes, a Markdown or web page's
	 * pictures were looked for in the current folder. Windows takes either. */
	{
		char *s = fz_strdup(ctx, path);
		for (char *q = s; *q; q++)
			if (*q == '\\')
				*q = '/';
		return s;
	}
#else
	return fz_strdup(ctx, path);
#endif
}

#ifdef __ANDROID__
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * A big file Android lends, read where it is (PaginautPlugin.openDirect): the path is a link, named
 * like the file, to /proc/self/fd/N, Android's handle to it. Opening the link again is refused (the
 * app has no storage permission, only the handle), so the file is read through the handle itself:
 * with positioned reads, as several threads read the same document and the handle's offset is shared.
 */
typedef struct
{
	int fd;
	unsigned char buf[16384];
} lent_file;

static int next_lent(fz_context *ctx, fz_stream *stm, size_t max)
{
	lent_file *f = stm->state;
	ssize_t n = pread(f->fd, f->buf, sizeof f->buf, (off_t)stm->pos);
	if (n < 0)
		fz_throw(ctx, FZ_ERROR_SYSTEM, "read error: %s", strerror(errno));
	stm->rp = f->buf;
	stm->wp = f->buf + n;
	stm->pos += n;
	if (n == 0)
		return EOF;
	return *stm->rp++;
}

/* fz_seek has made SEEK_CUR into SEEK_SET already. */
static void seek_lent(fz_context *ctx, fz_stream *stm, int64_t offset, int whence)
{
	lent_file *f = stm->state;
	if (whence == SEEK_END)
	{
		struct stat st;
		if (fstat(f->fd, &st) < 0)
			fz_throw(ctx, FZ_ERROR_SYSTEM, "cannot seek: %s", strerror(errno));
		offset += st.st_size;
	}
	if (offset < 0)
		fz_throw(ctx, FZ_ERROR_SYSTEM, "cannot seek before the start");
	stm->pos = offset;
	stm->rp = f->buf;
	stm->wp = f->buf;
}

static void drop_lent(fz_context *ctx, void *state)
{
	lent_file *f = state;
	close(f->fd);
	fz_free(ctx, f);
}

/* The handle behind a link to /proc/self/fd/N, or -1 for an ordinary file. */
static int lent_handle(const char *path)
{
	char target[64];
	ssize_t n = readlink(path, target, sizeof target - 1);
	if (n <= 0)
		return -1;
	target[n] = 0;
	if (strncmp(target, "/proc/self/fd/", 14))
		return -1;
	return atoi(target + 14);
}

static fz_stream *open_lent(fz_context *ctx, int handle)
{
	lent_file *f;
	fz_stream *stm;
	/* A handle of its own (this document's to close), reading the same file. */
	int fd = dup(handle);
	if (fd < 0)
		fz_throw(ctx, FZ_ERROR_SYSTEM, "cannot read the file: %s", strerror(errno));
	fz_try(ctx)
		f = fz_malloc_struct(ctx, lent_file);
	fz_catch(ctx)
	{
		close(fd);
		fz_rethrow(ctx);
	}
	f->fd = fd;
	stm = fz_new_stream(ctx, f, next_lent, drop_lent);
	stm->seek = seek_lent;
	return stm;
}

/*
 * Files the isolated engine is given (engine.rs): paths "fd:N/name", where N is a handle the app passed
 * over and name tells MuPDF the kind of file. Read through the handle like a lent file, and written
 * through it: the engine itself can't open or make any file.
 */
static int fd_path(const char *p)
{
	if (strncmp(p, "fd:", 3))
		return -1;
	return atoi(p + 3);
}

static const char *fd_name(const char *p)
{
	const char *s = strchr(p, '/');
	return s ? s + 1 : p;
}

typedef struct
{
	int fd;
} fd_out;

static void fd_out_write(fz_context *ctx, void *state, const void *data, size_t n)
{
	fd_out *o = state;
	const char *s = data;
	while (n)
	{
		ssize_t k = write(o->fd, s, n);
		if (k < 0 && errno == EINTR)
			continue;
		if (k <= 0)
			fz_throw(ctx, FZ_ERROR_SYSTEM, "cannot write: %s", strerror(errno));
		s += k;
		n -= (size_t)k;
	}
}

static void fd_out_seek(fz_context *ctx, void *state, int64_t offset, int whence)
{
	fd_out *o = state;
	if (lseek(o->fd, (off_t)offset, whence) < 0)
		fz_throw(ctx, FZ_ERROR_SYSTEM, "cannot seek: %s", strerror(errno));
}

static int64_t fd_out_tell(fz_context *ctx, void *state)
{
	fd_out *o = state;
	return (int64_t)lseek(o->fd, 0, SEEK_CUR);
}

static void fd_out_drop(fz_context *ctx, void *state)
{
	fd_out *o = state;
	close(o->fd);
	fz_free(ctx, o);
}

/* An output writing the handle's file: from its start (emptied first), or after what's there (`append`: an
 * incremental save adds its changes to the file as it is, as pdf_save_document's own append does). */
static fz_output *fd_output(fz_context *ctx, int handle, int append)
{
	fd_out *o;
	fz_output *out;
	int fd = dup(handle);
	if (fd < 0)
		fz_throw(ctx, FZ_ERROR_SYSTEM, "cannot write the file: %s", strerror(errno));
	if (append ? lseek(fd, 0, SEEK_END) < 0 : (ftruncate(fd, 0) < 0 || lseek(fd, 0, SEEK_SET) < 0))
	{
		close(fd);
		fz_throw(ctx, FZ_ERROR_SYSTEM, "cannot write the file: %s", strerror(errno));
	}
	fz_try(ctx)
		o = fz_malloc_struct(ctx, fd_out);
	fz_catch(ctx)
	{
		close(fd);
		fz_rethrow(ctx);
	}
	o->fd = fd;
	out = fz_new_output(ctx, 8192, o, fd_out_write, NULL, fd_out_drop);
	out->seek = fd_out_seek;
	out->tell = fd_out_tell;
	return out;
}
#else
static int fd_path(const char *p)
{
	(void)p;
	return -1;
}
#endif

/* An archive (EPUB, CBZ…) at `p`: a path, or a handle the isolated engine was given. */
static fz_archive *open_archive_at(fz_context *ctx, const char *p)
{
#ifdef __ANDROID__
	int h = fd_path(p);
	if (h >= 0)
	{
		fz_archive *zip = NULL;
		fz_stream *stm = open_lent(ctx, h);
		fz_try(ctx)
			zip = fz_open_archive_with_stream(ctx, stm);
		fz_always(ctx)
			fz_drop_stream(ctx, stm);
		fz_catch(ctx)
			fz_rethrow(ctx);
		return zip;
	}
#endif
	return fz_open_archive(ctx, p);
}

/* Where a document writer or a PDF save writes: a path, or a handle the isolated engine was given (`append`:
 * after what the file has). */
static fz_output *open_output_at(fz_context *ctx, const char *p, int append)
{
#ifdef __ANDROID__
	int h = fd_path(p);
	if (h >= 0)
		return fd_output(ctx, h, append);
#endif
	return fz_new_output_with_path(ctx, p, append);
}

fo_doc *fo_open(fo_ctx *c, const char *path)
{
	fz_document *doc = NULL;
	char *p = NULL;
	fz_var(p);
	fz_try(CTX)
	{
		p = os_path(CTX, path);
#ifdef __ANDROID__
		{
			int handle = fd_path(p);
			if (handle >= 0)
			{
				fz_stream *stm = open_lent(CTX, handle);
				fz_try(CTX)
					doc = fz_open_document_with_stream(CTX, fd_name(p), stm);
				fz_always(CTX)
					fz_drop_stream(CTX, stm);
				fz_catch(CTX)
					fz_rethrow(CTX);
				break;
			}
			handle = lent_handle(p);
			if (handle >= 0)
			{
				fz_stream *stm = open_lent(CTX, handle);
				fz_try(CTX)
					/* The link's name tells MuPDF the kind of file. */
					doc = fz_open_document_with_stream(CTX, p, stm);
				fz_always(CTX)
					fz_drop_stream(CTX, stm);
				fz_catch(CTX)
					fz_rethrow(CTX);
				break;
			}
		}
#endif
		doc = fz_open_document(CTX, p);
	}
	fz_always(CTX)
		fz_free(CTX, p);
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return (fo_doc *)doc;
}

/* A document from bytes in memory (`magic`: its kind, e.g. "md"), reading what it links to (pictures) from the
 * folder `dir` if given. */
fo_doc *fo_open_buffer(fo_ctx *c, const char *magic, const unsigned char *data, size_t len, const char *dir)
{
	fz_document *doc = NULL;
	fz_buffer *buf = NULL;
	fz_stream *stm = NULL;
	fz_archive *arch = NULL;
	char *p = NULL;
	fz_var(buf);
	fz_var(stm);
	fz_var(arch);
	fz_var(p);
	fz_try(CTX)
	{
		buf = fz_new_buffer_from_copied_data(CTX, data, len);
		stm = fz_open_buffer(CTX, buf);
		if (dir && *dir)
		{
			p = os_path(CTX, dir);
			if (fz_is_directory(CTX, p))
				arch = fz_open_directory(CTX, p);
		}
		doc = fz_open_document_with_stream_and_dir(CTX, magic, stm, arch);
	}
	fz_always(CTX)
	{
		fz_free(CTX, p);
		fz_drop_archive(CTX, arch);
		fz_drop_stream(CTX, stm);
		fz_drop_buffer(CTX, buf);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return (fo_doc *)doc;
}

void fo_doc_drop(fo_ctx *c, fo_doc *d) { fz_drop_document(CTX, (fz_document *)d); }

int fo_needs_password(fo_ctx *c, fo_doc *d) { return fz_needs_password(CTX, (fz_document *)d); }

int fo_authenticate(fo_ctx *c, fo_doc *d, const char *password)
{
	int ok = 0;
	fz_try(CTX)
		ok = fz_authenticate_password(CTX, (fz_document *)d, password);
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return ok;
}

int fo_is_reflowable(fo_ctx *c, fo_doc *d) { return fz_is_document_reflowable(CTX, (fz_document *)d); }

int fo_layout(fo_ctx *c, fo_doc *d, float w, float h, float em)
{
	fz_try(CTX)
		fz_layout_document(CTX, (fz_document *)d, w, h, em);
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}

int fo_is_pdf(fo_ctx *c, fo_doc *d) { return pdf_specifics(CTX, (fz_document *)d) != NULL; }

int fo_count_pages(fo_ctx *c, fo_doc *d)
{
	int n = -1;
	fz_try(CTX)
		n = fz_count_pages(CTX, (fz_document *)d);
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return n;
}

int fo_metadata(fo_ctx *c, fo_doc *d, const char *key, char *buf, int size)
{
	int n = -1;
	fz_try(CTX)
		n = fz_lookup_metadata(CTX, (fz_document *)d, key, buf, (size_t)size);
	fz_catch(CTX)
		return -1;
	return n;
}

/* fz_append_printf for JSON. MuPDF's %g writes PDF's compact numbers, which drop the leading zero
 * (".5", "-.25"): not JSON. Its formatting is kept (it turns NaN into 0, which the C library
 * doesn't) and the zero put back, outside strings. */
static void json_printf(fz_context *ctx, fz_buffer *buf, const char *fmt, ...)
{
	char line[512], *text = line, *whole = NULL;
	va_list ap;
	size_t n;
	int in_string = 0;
	va_start(ap, fmt);
	n = fz_vsnprintf(line, sizeof line, fmt, ap);
	va_end(ap);
	fz_var(whole);
	fz_try(ctx)
	{
		if (n >= sizeof line)
		{
			text = whole = fz_malloc(ctx, n + 1);
			va_start(ap, fmt);
			fz_vsnprintf(whole, n + 1, fmt, ap);
			va_end(ap);
		}
		for (size_t i = 0; i < n; i++)
		{
			char ch = text[i];
			if (in_string)
			{
				if (ch == '\\' && i + 1 < n)
				{
					fz_append_byte(ctx, buf, ch);
					ch = text[++i];
				}
				else if (ch == '"')
					in_string = 0;
			}
			else if (ch == '"')
				in_string = 1;
			else if (ch == '.' && (i == 0 || text[i - 1] < '0' || text[i - 1] > '9'))
				fz_append_byte(ctx, buf, '0');
			fz_append_byte(ctx, buf, ch);
		}
	}
	fz_always(ctx)
		fz_free(ctx, whole);
	fz_catch(ctx)
		fz_rethrow(ctx);
}

static void outline_rec(fz_context *ctx, fz_document *doc, fz_buffer *b, fz_outline *o)
{
	int first = 1;
	fz_append_byte(ctx, b, '[');
	for (; o; o = o->next)
	{
		int page = -1;
		float y = o->y;
		if (!first)
			fz_append_byte(ctx, b, ',');
		first = 0;
		fz_try(ctx)
		{
			fz_location loc = o->page;
			/* EPUB (and other reflowable) outlines carry only a link: MuPDF leaves the
			   page at -1 and expects the reader to resolve the uri. */
			if (loc.page < 0 && o->uri)
			{
				fz_link_dest dest = fz_resolve_link_dest(ctx, doc, o->uri);
				loc = dest.loc;
				if (dest.type == FZ_LINK_DEST_XYZ || dest.type == FZ_LINK_DEST_FIT_H || dest.type == FZ_LINK_DEST_FIT_BH)
					y = dest.y;
			}
			if (loc.page >= 0)
				page = fz_page_number_from_location(ctx, doc, loc);
		}
		fz_catch(ctx)
			page = -1;
		fz_append_string(ctx, b, "{\"t\":");
		json_str(ctx, b, o->title ? o->title : "");
		json_printf(ctx, b, ",\"p\":%d,\"y\":%g", page, y);
		if (o->down)
		{
			fz_append_string(ctx, b, ",\"k\":");
			outline_rec(ctx, doc, b, o->down);
		}
		fz_append_byte(ctx, b, '}');
	}
	fz_append_byte(ctx, b, ']');
}

char *fo_outline_json(fo_ctx *c, fo_doc *d)
{
	fz_outline *o = NULL;
	fz_buffer *b = NULL;
	char *s = NULL;
	fz_var(o);
	fz_var(b);
	fz_try(CTX)
	{
		o = fz_load_outline(CTX, (fz_document *)d);
		b = fz_new_buffer(CTX, 1024);
		outline_rec(CTX, (fz_document *)d, b, o);
		s = buffer_to_string(CTX, b);
	}
	fz_always(CTX)
	{
		fz_drop_outline(CTX, o);
		fz_drop_buffer(CTX, b);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

/* ---------------------------------------------------------------- pages */

/* Loading and drawing pages can make MuPDF (re)generate a field's
 * appearance. That isn't an edit: it must not become an undo step, and it
 * must not wipe out the redo history. These pause the journal around it. */
static pdf_journal *pause_journal(fz_context *ctx, fz_document *doc)
{
	pdf_document *pdf = doc ? pdf_specifics(ctx, doc) : NULL;
	pdf_journal *j;
	if (!pdf)
		return NULL;
	j = pdf->journal;
	pdf->journal = NULL;
	return j;
}

static void resume_journal(fz_context *ctx, fz_document *doc, pdf_journal *j)
{
	pdf_document *pdf = doc ? pdf_specifics(ctx, doc) : NULL;
	if (pdf && j)
		pdf->journal = j;
}

fo_page *fo_page_load(fo_ctx *c, fo_doc *d, int index)
{
	fz_page *p = NULL;
	pdf_journal *j = pause_journal(CTX, (fz_document *)d);
	fz_try(CTX)
		p = fz_load_page(CTX, (fz_document *)d, index);
	fz_always(CTX)
		resume_journal(CTX, (fz_document *)d, j);
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return (fo_page *)p;
}

void fo_page_drop(fo_ctx *c, fo_page *p) { fz_drop_page(CTX, (fz_page *)p); }

int fo_page_bounds(fo_ctx *c, fo_page *p, float out[4])
{
	fz_rect r;
	fz_try(CTX)
		r = fz_bound_page(CTX, (fz_page *)p);
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	out[0] = r.x0; out[1] = r.y0; out[2] = r.x1; out[3] = r.y1;
	return 0;
}

int fo_page_label(fo_ctx *c, fo_page *p, char *buf, int size)
{
	fz_try(CTX)
		fz_page_label(CTX, (fz_page *)p, buf, size);
	fz_catch(CTX)
	{
		buf[0] = 0;
		return -1;
	}
	return 0;
}

char *fo_links_json(fo_ctx *c, fo_doc *d, fo_page *p)
{
	fz_link *links = NULL, *l;
	fz_buffer *b = NULL;
	char *s = NULL;
	fz_rect pb;
	int first = 1;
	fz_var(links);
	fz_var(b);
	fz_try(CTX)
	{
		pb = fz_bound_page(CTX, (fz_page *)p);
		links = fz_load_links(CTX, (fz_page *)p);
		b = fz_new_buffer(CTX, 256);
		fz_append_byte(CTX, b, '[');
		for (l = links; l; l = l->next)
		{
			if (!l->uri)
				continue;
			if (!first)
				fz_append_byte(CTX, b, ',');
			first = 0;
			json_printf(CTX, b, "{\"r\":[%g,%g,%g,%g]", l->rect.x0 - pb.x0, l->rect.y0 - pb.y0, l->rect.x1 - pb.x0, l->rect.y1 - pb.y0);
			if (fz_is_external_link(CTX, l->uri))
			{
				fz_append_string(CTX, b, ",\"u\":");
				json_str(CTX, b, l->uri);
			}
			else
			{
				float x = 0, y = 0;
				int page = -1;
				fz_try(CTX)
					page = fz_page_number_from_location(CTX, (fz_document *)d, fz_resolve_link(CTX, (fz_document *)d, l->uri, &x, &y));
				fz_catch(CTX)
					page = -1;
				json_printf(CTX, b, ",\"p\":%d,\"y\":%g", page, y);
			}
			fz_append_byte(CTX, b, '}');
		}
		fz_append_byte(CTX, b, ']');
		s = buffer_to_string(CTX, b);
	}
	fz_always(CTX)
	{
		fz_drop_link(CTX, links);
		fz_drop_buffer(CTX, b);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

/* The page with fillable fields left out (the app draws those itself as
 * inputs); push buttons and signature fields are kept. */
static fz_display_list *list_without_fields(fz_context *ctx, fz_page *page)
{
	fz_display_list *l = fz_new_display_list(ctx, fz_bound_page(ctx, page));
	fz_device *dev = NULL;
	fz_var(dev);
	fz_try(ctx)
	{
		pdf_page *pp = pdf_page_from_fz_page(ctx, page);
		dev = fz_new_list_device(ctx, l);
		fz_run_page_contents(ctx, page, dev, fz_identity, NULL);
		fz_run_page_annots(ctx, page, dev, fz_identity, NULL);
		if (pp)
			for (pdf_annot *w = pdf_first_widget(ctx, pp); w; w = pdf_next_widget(ctx, w))
			{
				int t = pdf_widget_type(ctx, w);
				if (t == PDF_WIDGET_TYPE_BUTTON || t == PDF_WIDGET_TYPE_SIGNATURE || t == PDF_WIDGET_TYPE_UNKNOWN)
					pdf_run_annot(ctx, w, dev, fz_identity, NULL);
			}
		fz_close_device(ctx, dev);
	}
	fz_always(ctx)
		fz_drop_device(ctx, dev);
	fz_catch(ctx)
	{
		fz_drop_display_list(ctx, l);
		fz_rethrow(ctx);
	}
	return l;
}

fo_list *fo_list_new(fo_ctx *c, fo_page *p, int extras)
{
	fz_display_list *l = NULL;
	fz_document *doc = ((fz_page *)p)->doc;
	pdf_journal *j = pause_journal(CTX, doc);
	fz_try(CTX)
	{
		if (extras == 2)
			l = list_without_fields(CTX, (fz_page *)p);
		else if (extras)
			l = fz_new_display_list_from_page(CTX, (fz_page *)p);
		else
			l = fz_new_display_list_from_page_contents(CTX, (fz_page *)p);
	}
	fz_always(CTX)
		resume_journal(CTX, doc, j);
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return (fo_list *)l;
}

void fo_list_drop(fo_ctx *c, fo_list *l) { fz_drop_display_list(CTX, (fz_display_list *)l); }

/* ---------------------------------------------------------------- rendering */

static fz_matrix page_matrix(fz_rect b, float scale, int rotate)
{
	fz_matrix m = fz_concat(fz_translate(-b.x0, -b.y0), fz_scale(scale, scale));
	fz_rect r;
	if (rotate % 360)
		m = fz_concat(m, fz_rotate((float)rotate));
	r = fz_transform_rect(b, m);
	return fz_concat(m, fz_translate(-r.x0, -r.y0));
}

void fo_render_size(const float bf[4], float scale, int rotate, int *w, int *h)
{
	fz_rect b = fz_make_rect(bf[0], bf[1], bf[2], bf[3]);
	fz_rect r = fz_transform_rect(b, page_matrix(b, scale, rotate));
	*w = (int)(r.x1 - r.x0 + 0.5f);
	*h = (int)(r.y1 - r.y0 + 0.5f);
}

int fo_render(fo_ctx *c, fo_list *l, const float bf[4], float scale, int rotate,
	const int clip[4], unsigned char *out, fo_cookie *k)
{
	fz_pixmap *pix = NULL;
	fz_device *dev = NULL;
	fz_var(pix);
	fz_var(dev);
	fz_try(CTX)
	{
		fz_rect b = fz_make_rect(bf[0], bf[1], bf[2], bf[3]);
		fz_matrix m = page_matrix(b, scale, rotate);
		fz_irect area = fz_make_irect(clip[0], clip[1], clip[2], clip[3]);
		pix = fz_new_pixmap_with_bbox_and_data(CTX, fz_device_rgb(CTX), area, NULL, 1, out);
		fz_clear_pixmap_with_value(CTX, pix, 255);
		dev = fz_new_draw_device(CTX, fz_identity, pix);
		fz_run_display_list(CTX, (fz_display_list *)l, dev, m, fz_rect_from_irect(area), (fz_cookie *)k);
		fz_close_device(CTX, dev);
	}
	fz_always(CTX)
	{
		fz_drop_device(CTX, dev);
		fz_drop_pixmap(CTX, pix);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	if (k && ((fz_cookie *)k)->abort)
		return 1;
	return 0;
}

/* What words are made of, in any script. */
static int in_word(int c)
{
	int g;
	if (c == '_')
		return 1;
	g = ucdn_get_general_category(c);
	return (g >= UCDN_GENERAL_CATEGORY_LL && g <= UCDN_GENERAL_CATEGORY_LU) || (g >= UCDN_GENERAL_CATEGORY_MC && g <= UCDN_GENERAL_CATEGORY_NO);
}

/* The match doesn't start or end inside a word. */
static int whole_word(const fz_search_match *m)
{
	const fz_stext_char *before = NULL, *ch;
	if (in_word(m->begin.ch->c))
	{
		for (ch = m->begin.line->first_char; ch && ch != m->begin.ch; ch = ch->next)
			before = ch;
		if (before && in_word(before->c))
			return 0;
	}
	return !(m->end.ch->next && in_word(m->end.ch->c) && in_word(m->end.ch->next->c));
}

/* flags: 1 match case, 2 the needle is a pattern, 4 whole words only. */
char *fo_text_match_json(fo_ctx *c, fo_text *t, const float b[4], const char *needle, int flags, int snippets)
{
	enum { MAX_QUADS = 2000 };
	fz_search *search = NULL;
	fz_buffer *buf = NULL, *line = NULL;
	char *s = NULL;
	fz_var(search);
	fz_var(buf);
	fz_var(line);
	fz_try(CTX)
	{
		int hits = 0, quads = 0, opts = FZ_SEARCH_EXACT;
		if (!(flags & 1))
			opts |= FZ_SEARCH_IGNORE_CASE | FZ_SEARCH_IGNORE_DIACRITICS;
		if (flags & 2)
			opts |= FZ_SEARCH_REGEXP;
		search = fz_new_search(CTX, needle, (fz_search_options)opts);
		fz_feed_search(CTX, search, fz_keep_stext_page(CTX, (fz_stext_page *)t), 0);
		buf = fz_new_buffer(CTX, 256);
		line = fz_new_buffer(CTX, 128);
		fz_append_byte(CTX, buf, '[');
		while (quads < MAX_QUADS)
		{
			fz_search_result res = fz_search_forwards(CTX, search);
			const fz_search_match *m;
			if (res.reason == FZ_SEARCH_COMPLETE)
				break;
			if (res.reason == FZ_SEARCH_MORE_INPUT)
			{
				fz_feed_search(CTX, search, NULL, res.u.seq_needed);
				continue;
			}
			m = res.u.match;
			if (m->num_quads < 1 || ((flags & 4) && !whole_word(m)))
				continue;
			fz_append_string(CTX, buf, hits++ ? ",{\"q\":[" : "{\"q\":[");
			for (int i = 0; i < m->num_quads; i++, quads++)
			{
				float q[8];
				put_quad(q, m->quads[i].quad, b);
				json_printf(CTX, buf, i ? ",%g,%g,%g,%g,%g,%g,%g,%g" : "%g,%g,%g,%g,%g,%g,%g,%g", q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]);
			}
			fz_append_byte(CTX, buf, ']');
			if (snippets)
			{
				fz_quad q = m->quads[0].quad;
				fz_clear_buffer(CTX, line);
				line_text_at(CTX, line, (fz_stext_page *)t, fz_make_point((q.ul.x + q.lr.x) / 2, (q.ul.y + q.lr.y) / 2));
				fz_append_string(CTX, buf, ",\"s\":");
				fz_terminate_buffer(CTX, line);
				json_str(CTX, buf, fz_string_from_buffer(CTX, line));
			}
			fz_append_byte(CTX, buf, '}');
		}
		fz_append_byte(CTX, buf, ']');
		s = buffer_to_string(CTX, buf);
	}
	fz_always(CTX)
	{
		fz_drop_search(CTX, search);
		fz_drop_buffer(CTX, buf);
		fz_drop_buffer(CTX, line);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

char *fo_image_rects_json(fo_ctx *c, fo_list *l, const float b[4])
{
	fz_stext_page *t = NULL;
	fz_buffer *buf = NULL;
	char *s = NULL;
	fz_var(t);
	fz_var(buf);
	fz_try(CTX)
	{
		fz_stext_options opts;
		int first = 1;
		fz_init_stext_options(CTX, &opts);
		opts.flags |= FZ_STEXT_PRESERVE_IMAGES;
		t = fz_new_stext_page_from_display_list(CTX, (fz_display_list *)l, &opts);
		buf = fz_new_buffer(CTX, 128);
		fz_append_byte(CTX, buf, '[');
		for (fz_stext_block *block = t->first_block; block; block = block->next)
		{
			if (block->type != FZ_STEXT_BLOCK_IMAGE)
				continue;
			/* Pictures with a transparent background (signatures, logos) darken with the text. */
			if (block->u.i.image && block->u.i.image->mask)
				continue;
			if (!first)
				fz_append_byte(CTX, buf, ',');
			first = 0;
			json_printf(CTX, buf, "[%g,%g,%g,%g]", block->bbox.x0 - b[0], block->bbox.y0 - b[1], block->bbox.x1 - b[0], block->bbox.y1 - b[1]);
		}
		fz_append_byte(CTX, buf, ']');
		s = buffer_to_string(CTX, buf);
	}
	fz_always(CTX)
	{
		fz_drop_stext_page(CTX, t);
		fz_drop_buffer(CTX, buf);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

/* ---------------------------------------------------------------- reflow */

static void put_bbox(fz_context *ctx, fz_buffer *buf, fz_rect r, const float o[4])
{
	fz_append_printf(ctx, buf, "[%.1f,%.1f,%.1f,%.1f]", r.x0 - o[0], r.y0 - o[1], r.x1 - o[0], r.y1 - o[1]);
}

static fz_rect struct_bbox(fz_stext_block *b)
{
	fz_rect r = fz_empty_rect;
	for (; b; b = b->next)
	{
		if (b->type == FZ_STEXT_BLOCK_STRUCT && b->u.s.down)
			r = fz_union_rect(r, struct_bbox(b->u.s.down->first_block));
		else
			r = fz_union_rect(r, b->bbox);
	}
	return r;
}

/* Recognised (OCR) text uses an invisible font whose glyphs are all one width
 * (half an em, stretched to fit each word), so its fixed pitch and stretched size
 * say nothing about how the text looked. */
static int is_ocr_font(fz_context *ctx, fz_font *font)
{
	return font && strcmp(fz_font_name(ctx, font), "GlyphLessFont") == 0;
}

/* Text size of a character. MuPDF's size includes horizontal stretching; for OCR
 * text the glyph box height is the size the line was recognised at. */
static float char_size(fz_context *ctx, fz_stext_char *ch)
{
	if (is_ocr_font(ctx, ch->font))
		return hypotf(ch->quad.ul.x - ch->quad.ll.x, ch->quad.ul.y - ch->quad.ll.y);
	return ch->size;
}

static int char_style(fz_context *ctx, fz_stext_char *ch, float line_size, float baseline)
{
	int s = 0;
	if ((ch->flags & FZ_STEXT_BOLD) || (ch->font && fz_font_is_bold(ctx, ch->font)))
		s |= 1;
	if (ch->font && fz_font_is_italic(ctx, ch->font))
		s |= 2;
	if (ch->font && fz_font_is_monospaced(ctx, ch->font) && !is_ocr_font(ctx, ch->font))
		s |= 4;
	if (char_size(ctx, ch) < 0.8f * line_size && ch->origin.y < baseline - 0.15f * line_size)
		s |= 8;
	return s;
}

static void reflow_line(fz_context *ctx, fz_buffer *buf, fz_buffer *span, fz_stext_line *line, const float o[4])
{
	float line_size = 0, baseline = 0, size = -1;
	int style = -1, spans = 0;
	fz_stext_char *ch;
	for (ch = line->first_char; ch; ch = ch->next)
		if (char_size(ctx, ch) > line_size)
		{
			line_size = char_size(ctx, ch);
			baseline = ch->origin.y;
		}
	fz_append_string(ctx, buf, "{\"x\":");
	put_bbox(ctx, buf, line->bbox, o);
	if (line->flags & FZ_STEXT_LINE_FLAGS_JOINED)
		fz_append_string(ctx, buf, ",\"j\":1");
	fz_append_string(ctx, buf, ",\"s\":[");
	fz_clear_buffer(ctx, span);
	for (ch = line->first_char; ch; ch = ch->next)
	{
		float sz = floorf(char_size(ctx, ch) * 2 + 0.5f) / 2;
		int st = char_style(ctx, ch, line_size, baseline);
		if (span->len && (sz != size || st != style))
		{
			if (spans++)
				fz_append_byte(ctx, buf, ',');
			fz_append_byte(ctx, buf, '[');
			fz_terminate_buffer(ctx, span);
			json_str(ctx, buf, fz_string_from_buffer(ctx, span));
			json_printf(ctx, buf, ",%g,%d]", size, style);
			fz_clear_buffer(ctx, span);
		}
		size = sz;
		style = st;
		fz_append_rune(ctx, span, ch->c);
	}
	if (span->len)
	{
		if (spans++)
			fz_append_byte(ctx, buf, ',');
		fz_append_byte(ctx, buf, '[');
		fz_terminate_buffer(ctx, span);
		json_str(ctx, buf, fz_string_from_buffer(ctx, span));
		json_printf(ctx, buf, ",%g,%d]", size, style);
	}
	fz_append_string(ctx, buf, "]}");
}

/* In an e-book, a filled shape that's nearly white is a background (a book's CSS often gives pictures a white
 * one, drawn where the picture's box starts: at the foot of a page whose picture moved on to the next). It's
 * not a figure. */
static int background_shape(fz_stext_block *b)
{
	uint32_t c = b->u.v.argb;
	if (b->u.v.flags & FZ_STEXT_VECTOR_IS_STROKED)
		return 0;
	return ((c >> 16) & 0xff) >= 0xf0 && ((c >> 8) & 0xff) >= 0xf0 && (c & 0xff) >= 0xf0;
}

static void reflow_blocks(fz_context *ctx, fz_buffer *buf, fz_buffer *span, fz_stext_block *b, const float o[4], int flowing, int *n)
{
	for (; b; b = b->next)
	{
		switch (b->type)
		{
		case FZ_STEXT_BLOCK_TEXT:
		{
			int nl = 0;
			if (!b->u.t.first_line)
				break;
			fz_append_string(ctx, buf, (*n)++ ? ",{\"t\":\"p\",\"x\":" : "{\"t\":\"p\",\"x\":");
			put_bbox(ctx, buf, b->bbox, o);
			fz_append_string(ctx, buf, ",\"l\":[");
			for (fz_stext_line *line = b->u.t.first_line; line; line = line->next)
			{
				if (!line->first_char)
					continue;
				if (nl++)
					fz_append_byte(ctx, buf, ',');
				reflow_line(ctx, buf, span, line, o);
			}
			fz_append_string(ctx, buf, "]}");
			break;
		}
		case FZ_STEXT_BLOCK_IMAGE:
			fz_append_string(ctx, buf, (*n)++ ? ",{\"t\":\"i\",\"x\":" : "{\"t\":\"i\",\"x\":");
			put_bbox(ctx, buf, b->bbox, o);
			fz_append_byte(ctx, buf, '}');
			break;
		case FZ_STEXT_BLOCK_VECTOR:
			if (b->u.v.flags & (FZ_STEXT_VECTOR_IS_HIGHLIGHT | FZ_STEXT_VECTOR_IS_UNDERLINE | FZ_STEXT_VECTOR_IS_STRIKEOUT))
				break;
			if (flowing && background_shape(b))
				break;
			fz_append_string(ctx, buf, (*n)++ ? ",{\"t\":\"v\",\"x\":" : "{\"t\":\"v\",\"x\":");
			put_bbox(ctx, buf, b->bbox, o);
			fz_append_byte(ctx, buf, '}');
			break;
		case FZ_STEXT_BLOCK_STRUCT:
		{
			fz_stext_struct *s = b->u.s.down;
			if (!s)
				break;
			if (s->standard == FZ_STRUCTURE_TABLE)
			{
				fz_append_string(ctx, buf, (*n)++ ? ",{\"t\":\"tb\",\"x\":" : "{\"t\":\"tb\",\"x\":");
				put_bbox(ctx, buf, struct_bbox(s->first_block), o);
				fz_append_byte(ctx, buf, '}');
			}
			else
				reflow_blocks(ctx, buf, span, s->first_block, o, flowing, n);
			break;
		}
		default:
			break;
		}
	}
}

char *fo_reflow_json(fo_ctx *c, fo_list *l, const float b[4], int flowing)
{
	fz_stext_page *t = NULL;
	fz_buffer *buf = NULL, *span = NULL;
	char *s = NULL;
	fz_var(t);
	fz_var(buf);
	fz_var(span);
	fz_try(CTX)
	{
		fz_stext_options opts;
		int n = 0;
		fz_init_stext_options(CTX, &opts);
		/* No FZ_STEXT_SEGMENT: it costs ~60 ms a page. Column order is worked out
		 * by the app from the block boxes instead (XY-cut). */
		opts.flags |= FZ_STEXT_PRESERVE_IMAGES | FZ_STEXT_DEHYPHENATE | FZ_STEXT_COLLECT_VECTORS |
			FZ_STEXT_PARAGRAPH_BREAK | FZ_STEXT_TABLE_HUNT;
		t = fz_new_stext_page_from_display_list(CTX, (fz_display_list *)l, &opts);
		buf = fz_new_buffer(CTX, 4096);
		span = fz_new_buffer(CTX, 256);
		fz_append_printf(CTX, buf, "{\"w\":%.1f,\"h\":%.1f,\"b\":[", b[2] - b[0], b[3] - b[1]);
		reflow_blocks(CTX, buf, span, t->first_block, b, flowing, &n);
		fz_append_string(CTX, buf, "]}");
		s = buffer_to_string(CTX, buf);
	}
	fz_always(CTX)
	{
		fz_drop_stext_page(CTX, t);
		fz_drop_buffer(CTX, buf);
		fz_drop_buffer(CTX, span);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

/* ---------------------------------------------------------------- forms */

int fo_pdf_forms_init(fo_ctx *c, fo_doc *d, int *xfa)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	int n = 0;
	*xfa = 0;
	if (!pdf)
		return 0;
	fz_try(CTX)
	{
		pdf_obj *form = pdf_dict_getp(CTX, pdf_trailer(CTX, pdf), "Root/AcroForm");
		n = pdf_array_len(CTX, pdf_dict_get(CTX, form, PDF_NAME(Fields)));
		*xfa = pdf_dict_get(CTX, form, PDF_NAME(XFA)) != NULL;
		/* The journal gives undo/redo for form and annotation edits. */
		pdf_enable_journal(CTX, pdf);
		/* Form scripts: calculated totals, number/date formatting, validation (not in the viewer). */
		if (n > 0 && g_scripts)
			pdf_enable_js(CTX, pdf);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return n;
}

static const char *widget_type_name(int t)
{
	switch (t)
	{
	case PDF_WIDGET_TYPE_TEXT: return "text";
	case PDF_WIDGET_TYPE_CHECKBOX: return "checkbox";
	case PDF_WIDGET_TYPE_RADIOBUTTON: return "radio";
	case PDF_WIDGET_TYPE_COMBOBOX: return "combo";
	case PDF_WIDGET_TYPE_LISTBOX: return "list";
	case PDF_WIDGET_TYPE_SIGNATURE: return "signature";
	case PDF_WIDGET_TYPE_BUTTON: return "button";
	default: return "unknown";
	}
}

char *fo_widgets_json(fo_ctx *c, fo_page *p, const float b[4])
{
	pdf_page *page = pdf_page_from_fz_page(CTX, (fz_page *)p);
	fz_buffer *buf = NULL;
	char *s = NULL, *name = NULL;
	const char **opts = NULL, **exps = NULL;
	fz_var(buf);
	fz_var(name);
	fz_var(opts);
	fz_var(exps);
	if (!page)
		return fz_strdup(CTX, "[]");
	fz_try(CTX)
	{
		int first = 1;
		buf = fz_new_buffer(CTX, 1024);
		fz_append_byte(CTX, buf, '[');
		for (pdf_annot *w = pdf_first_widget(CTX, page); w; w = pdf_next_widget(CTX, w))
		{
			pdf_obj *obj = pdf_annot_obj(CTX, w);
			int type = pdf_widget_type(CTX, w);
			int flags = pdf_field_flags(CTX, obj);
			fz_rect r = pdf_bound_widget(CTX, w);
			const char *font = NULL;
			float size = 0, color[4] = { 0 };
			int ncolor = 0;
			if (!first)
				fz_append_byte(CTX, buf, ',');
			first = 0;
			fz_append_printf(CTX, buf, "{\"n\":%d,\"t\":\"%s\",\"r\":[%.2f,%.2f,%.2f,%.2f]", pdf_to_num(CTX, obj), widget_type_name(type),
				r.x0 - b[0], r.y0 - b[1], r.x1 - b[0], r.y1 - b[1]);
			name = pdf_load_field_name(CTX, obj);
			fz_append_string(CTX, buf, ",\"name\":");
			json_str(CTX, buf, name);
			fz_free(CTX, name);
			name = NULL;
			fz_append_string(CTX, buf, ",\"v\":");
			json_str(CTX, buf, pdf_field_value(CTX, obj));
			fz_append_printf(CTX, buf, ",\"ff\":%d", flags);
			if (pdf_widget_is_readonly(CTX, w))
				fz_append_string(CTX, buf, ",\"ro\":1");
			fz_try(CTX)
				pdf_annot_default_appearance(CTX, w, &font, &size, &ncolor, color);
			fz_catch(CTX)
				size = 0;
			json_printf(CTX, buf, ",\"fs\":%g,\"q\":%d", size, pdf_annot_quadding(CTX, w));
			if (type == PDF_WIDGET_TYPE_TEXT)
			{
				char *fv = NULL;
				fz_append_printf(CTX, buf, ",\"max\":%d,\"fmt\":%d", pdf_text_widget_max_len(CTX, w), pdf_text_widget_format(CTX, w));
				/* How the form's own format script shows the value ("Rs 37.50" for 37.5). */
				/* Running the script is not an edit: keep it out of the undo history. */
				{
					pdf_journal *journal = page->doc->journal;
					page->doc->journal = NULL;
					fz_try(CTX)
						fv = pdf_field_event_format(CTX, page->doc, obj);
					fz_always(CTX)
						page->doc->journal = journal;
					fz_catch(CTX)
						fv = NULL;
				}
				if (fv && strcmp(fv, pdf_field_value(CTX, obj)))
				{
					fz_append_string(CTX, buf, ",\"fv\":");
					json_str(CTX, buf, fv);
				}
				fz_free(CTX, fv);
			}
			if (type == PDF_WIDGET_TYPE_CHECKBOX || type == PDF_WIDGET_TYPE_RADIOBUTTON)
			{
				pdf_obj *as = pdf_dict_get(CTX, obj, PDF_NAME(AS));
				int on = as && !pdf_name_eq(CTX, as, PDF_NAME(Off));
				fz_append_printf(CTX, buf, ",\"on\":%d", on);
			}
			if (type == PDF_WIDGET_TYPE_COMBOBOX || type == PDF_WIDGET_TYPE_LISTBOX)
			{
				int n = pdf_choice_widget_options(CTX, w, 0, NULL);
				opts = fz_malloc_array(CTX, n > 0 ? n : 1, const char *);
				exps = fz_malloc_array(CTX, n > 0 ? n : 1, const char *);
				pdf_choice_widget_options(CTX, w, 0, opts);
				pdf_choice_widget_options(CTX, w, 1, exps);
				fz_append_string(CTX, buf, ",\"opts\":[");
				for (int i = 0; i < n; i++)
				{
					if (i)
						fz_append_byte(CTX, buf, ',');
					fz_append_byte(CTX, buf, '[');
					json_str(CTX, buf, opts[i] ? opts[i] : "");
					fz_append_byte(CTX, buf, ',');
					json_str(CTX, buf, exps[i] ? exps[i] : "");
					fz_append_byte(CTX, buf, ']');
				}
				fz_append_byte(CTX, buf, ']');
				fz_free(CTX, opts);
				fz_free(CTX, exps);
				opts = exps = NULL;
				if (pdf_choice_widget_is_multiselect(CTX, w))
					fz_append_string(CTX, buf, ",\"multi\":1");
			}
			if (type == PDF_WIDGET_TYPE_SIGNATURE && pdf_widget_is_signed(CTX, w))
				fz_append_string(CTX, buf, ",\"signed\":1");
			fz_append_byte(CTX, buf, '}');
		}
		fz_append_byte(CTX, buf, ']');
		s = buffer_to_string(CTX, buf);
	}
	fz_always(CTX)
	{
		fz_drop_buffer(CTX, buf);
		fz_free(CTX, name);
		fz_free(CTX, opts);
		fz_free(CTX, exps);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

static pdf_annot *find_widget(fz_context *ctx, pdf_page *page, int num)
{
	for (pdf_annot *w = pdf_first_widget(ctx, page); w; w = pdf_next_widget(ctx, w))
		if (pdf_to_num(ctx, pdf_annot_obj(ctx, w)) == num)
			return w;
	return NULL;
}

/* Sets a text or choice field (scripts run: formatting, validation,
 * calculations). The value, the script's effects and the redrawn fields are
 * one undo step. Returns 1 accepted, 0 rejected by the form, -1 error. */
int fo_widget_set(fo_ctx *c, fo_page *p, int num, const char *value)
{
	pdf_page *page = pdf_page_from_fz_page(CTX, (fz_page *)p);
	int rc = -1;
	if (!page)
		return -1;
	fz_try(CTX)
	{
		pdf_annot *w = find_widget(CTX, page, num);
		if (!w)
			fz_throw(CTX, FZ_ERROR_ARGUMENT, "field not found");
		pdf_begin_operation(CTX, page->doc, "Fill in field");
		fz_try(CTX)
		{
			switch (pdf_widget_type(CTX, w))
			{
			case PDF_WIDGET_TYPE_TEXT:
				rc = pdf_set_text_field_value(CTX, w, value) ? 1 : 0;
				break;
			case PDF_WIDGET_TYPE_COMBOBOX:
			case PDF_WIDGET_TYPE_LISTBOX:
				rc = pdf_set_choice_field_value(CTX, w, value) ? 1 : 0;
				break;
			default:
				fz_throw(CTX, FZ_ERROR_ARGUMENT, "not a text or choice field");
			}
			pdf_update_open_pages(CTX, page->doc);
		}
		fz_always(CTX)
			pdf_end_operation(CTX, page->doc);
		fz_catch(CTX)
			fz_rethrow(CTX);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return rc;
}

/* Checkbox or radio button. Returns 1 on success, -1 error. */
int fo_widget_toggle(fo_ctx *c, fo_page *p, int num)
{
	pdf_page *page = pdf_page_from_fz_page(CTX, (fz_page *)p);
	if (!page)
		return -1;
	fz_try(CTX)
	{
		pdf_annot *w = find_widget(CTX, page, num);
		if (!w)
			fz_throw(CTX, FZ_ERROR_ARGUMENT, "field not found");
		pdf_begin_operation(CTX, page->doc, "Toggle field");
		fz_try(CTX)
		{
			pdf_toggle_widget(CTX, w);
			pdf_update_open_pages(CTX, page->doc);
		}
		fz_always(CTX)
			pdf_end_operation(CTX, page->doc);
		fz_catch(CTX)
			fz_rethrow(CTX);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 1;
}

static int gone_from_document(fz_context *ctx, void *doc, void *key, int keylen, void *val)
{
	int num = pdf_to_num(ctx, val);
	(void)key;
	(void)keylen;
	if (num > 0 && num < pdf_xref_len(ctx, doc))
	{
		int type = pdf_get_xref_entry_no_null(ctx, doc, num)->type;
		if (type != 0 && type != 'f')
			return 0;
	}
	pdf_drop_obj(ctx, val);
	return 1;
}

/* MuPDF remembers the fonts, pictures and colours it added to a document, to use them again. Undo takes them out, and it
 * went on remembering them: what was added next was set in a font, or showed a picture, that wasn't there, and was saved
 * so. Forgets those that are gone. */
static void forget_gone(fz_context *ctx, pdf_document *doc)
{
	if (doc->resources.fonts)
		fz_hash_filter(ctx, doc->resources.fonts, doc, gone_from_document);
	if (doc->resources.colorspaces)
		fz_hash_filter(ctx, doc->resources.colorspaces, doc, gone_from_document);
	if (doc->resources.images)
		fz_hash_filter(ctx, doc->resources.images, doc, gone_from_document);
}

/* Takes back a step that failed halfway, as undo does. */
static void abandon_step(fz_context *ctx, pdf_document *doc)
{
	pdf_abandon_operation(ctx, doc);
	forget_gone(ctx, doc);
}

/* Undo (redo = 0) or redo one journal step. Returns 1 if a step was taken, 2 if
 * that step added, removed or resized pages. */
int fo_pdf_undo(fo_ctx *c, fo_doc *d, int redo)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	int done = 0;
	if (!pdf)
		return 0;
	fz_try(CTX)
	{
		if (redo ? pdf_can_redo(CTX, pdf) : pdf_can_undo(CTX, pdf))
		{
			int steps, cur = pdf_undoredo_state(CTX, pdf, &steps);
			const char *title = pdf_undoredo_step(CTX, pdf, redo ? cur : cur - 1);
			int layout = title && (!strcmp(title, "Page size") || !strncmp(title, "Insert ", 7));
			/* The journal restores the fields' drawn appearance too; redrawing
			 * here would be a new edit and wipe out the redo history. */
			if (redo)
				pdf_redo(CTX, pdf);
			else
				pdf_undo(CTX, pdf);
			forget_gone(CTX, pdf);
			done = layout ? 2 : 1;
		}
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return done;
}

/* Where the undo journal stands (steps that can be undone), or -1 when the document has no journal. */
int fo_pdf_journal_pos(fo_ctx *c, fo_doc *d)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	int steps = 0, pos = -1;
	if (!pdf || !pdf->journal)
		return -1;
	fz_try(CTX)
		pos = pdf_undoredo_state(CTX, pdf, &steps);
	fz_catch(CTX)
		pos = -1;
	return pos;
}

int fo_pdf_has_changes(fo_ctx *c, fo_doc *d)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	int r = 0;
	if (!pdf)
		return 0;
	fz_try(CTX)
		r = pdf_has_unsaved_changes(CTX, pdf);
	fz_catch(CTX)
		r = 0;
	return r;
}

/* Clears every field to its default value (one undo step). */
int fo_pdf_reset_form(fo_ctx *c, fo_doc *d)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	if (!pdf)
		return -1;
	fz_try(CTX)
	{
		pdf_begin_operation(CTX, pdf, "Clear form");
		fz_try(CTX)
		{
			pdf_reset_form(CTX, pdf, NULL, 0);
			pdf_update_open_pages(CTX, pdf);
		}
		fz_always(CTX)
			pdf_end_operation(CTX, pdf);
		fz_catch(CTX)
			fz_rethrow(CTX);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 1;
}

/* Turns fields (and optionally annotations) into plain page content. */
int fo_pdf_bake(fo_ctx *c, fo_doc *d, int annots)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	if (!pdf)
		return -1;
	fz_try(CTX)
		pdf_bake_document(CTX, pdf, annots, 1);
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 1;
}

/* ---------------------------------------------------------------- annotations */

static void put_color(fz_context *ctx, fz_buffer *buf, const char *key, int n, const float *c)
{
	float rgb[3] = { 0, 0, 0 };
	if (n == 1)
		rgb[0] = rgb[1] = rgb[2] = c[0];
	else if (n == 3)
		rgb[0] = c[0], rgb[1] = c[1], rgb[2] = c[2];
	else if (n == 4)
	{
		rgb[0] = 1 - fz_min(1, c[0] + c[3]);
		rgb[1] = 1 - fz_min(1, c[1] + c[3]);
		rgb[2] = 1 - fz_min(1, c[2] + c[3]);
	}
	else
		return;
	fz_append_printf(ctx, buf, ",\"%s\":[%.3f,%.3f,%.3f]", key, rgb[0], rgb[1], rgb[2]);
}

/* JSON list of the page's annotations (not form fields or popups):
 * [{"n":objnum,"t":type,"r":[bbox],"c":[rgb],"ic":[rgb],"o":opacity,"bw":width,
 *   "text","author","date":unix,"icon","q":[quads],"ink":[[x,y,..]..],"line":[x0,y0,x1,y1],"le":[start,end],"fs":size}] */
char *fo_annots_json(fo_ctx *c, fo_page *p, const float b[4])
{
	pdf_page *page = pdf_page_from_fz_page(CTX, (fz_page *)p);
	fz_buffer *buf = NULL;
	char *s = NULL;
	fz_var(buf);
	if (!page)
		return fz_strdup(CTX, "[]");
	fz_try(CTX)
	{
		int first = 1;
		buf = fz_new_buffer(CTX, 1024);
		fz_append_byte(CTX, buf, '[');
		for (pdf_annot *a = pdf_first_annot(CTX, page); a; a = pdf_next_annot(CTX, a))
		{
			enum pdf_annot_type type = pdf_annot_type(CTX, a);
			/* The annotation's own Rect where it has one (moving/resizing keeps its
			 * size exactly); otherwise the drawn bounds. */
			fz_rect r = pdf_annot_has_rect(CTX, a) ? pdf_annot_rect(CTX, a) : pdf_bound_annot(CTX, a);
			float col[4];
			int n;
			if (type == PDF_ANNOT_POPUP || type == PDF_ANNOT_WIDGET)
				continue;
			if (!first)
				fz_append_byte(CTX, buf, ',');
			first = 0;
			fz_append_printf(CTX, buf, "{\"n\":%d,\"t\":\"%s\",\"r\":[%.2f,%.2f,%.2f,%.2f]", pdf_to_num(CTX, pdf_annot_obj(CTX, a)),
				pdf_string_from_annot_type(CTX, type), r.x0 - b[0], r.y0 - b[1], r.x1 - b[0], r.y1 - b[1]);
			pdf_annot_color(CTX, a, &n, col);
			put_color(CTX, buf, "c", n, col);
			if (pdf_annot_has_interior_color(CTX, a))
			{
				pdf_annot_interior_color(CTX, a, &n, col);
				put_color(CTX, buf, "ic", n, col);
			}
			fz_append_printf(CTX, buf, ",\"o\":%.3f", pdf_annot_opacity(CTX, a));
			if (pdf_annot_has_border(CTX, a))
				fz_append_printf(CTX, buf, ",\"bw\":%.2f", pdf_annot_border_width(CTX, a));
			fz_append_string(CTX, buf, ",\"text\":");
			json_str(CTX, buf, pdf_annot_contents(CTX, a));
			if (pdf_annot_has_author(CTX, a))
			{
				fz_append_string(CTX, buf, ",\"author\":");
				json_str(CTX, buf, pdf_annot_author(CTX, a));
			}
			{
				/* fz_append_printf has no 64-bit integers. */
				char tmp[32];
				snprintf(tmp, sizeof tmp, "%lld", (long long)pdf_annot_modification_date(CTX, a));
				fz_append_printf(CTX, buf, ",\"date\":%s", tmp);
			}
			if (pdf_annot_has_icon_name(CTX, a))
			{
				fz_append_string(CTX, buf, ",\"icon\":");
				json_str(CTX, buf, pdf_annot_icon_name(CTX, a));
			}
			if (pdf_annot_has_quad_points(CTX, a))
			{
				int nq = pdf_annot_quad_point_count(CTX, a);
				fz_append_string(CTX, buf, ",\"q\":[");
				for (int i = 0; i < nq; i++)
				{
					float q[8];
					put_quad(q, pdf_annot_quad_point(CTX, a, i), b);
					fz_append_printf(CTX, buf, "%s%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f", i ? "," : "", q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]);
				}
				fz_append_byte(CTX, buf, ']');
			}
			if (pdf_annot_has_ink_list(CTX, a))
			{
				int ns = pdf_annot_ink_list_count(CTX, a);
				fz_append_string(CTX, buf, ",\"ink\":[");
				for (int i = 0; i < ns; i++)
				{
					int nv = pdf_annot_ink_list_stroke_count(CTX, a, i);
					fz_append_string(CTX, buf, i ? ",[" : "[");
					for (int k = 0; k < nv; k++)
					{
						fz_point v = pdf_annot_ink_list_stroke_vertex(CTX, a, i, k);
						fz_append_printf(CTX, buf, "%s%.2f,%.2f", k ? "," : "", v.x - b[0], v.y - b[1]);
					}
					fz_append_byte(CTX, buf, ']');
				}
				fz_append_byte(CTX, buf, ']');
			}
			if (pdf_annot_has_line(CTX, a))
			{
				fz_point pa, pb;
				enum pdf_line_ending s0, s1;
				pdf_annot_line(CTX, a, &pa, &pb);
				pdf_annot_line_ending_styles(CTX, a, &s0, &s1);
				fz_append_printf(CTX, buf, ",\"line\":[%.2f,%.2f,%.2f,%.2f],\"le\":[%d,%d]", pa.x - b[0], pa.y - b[1], pb.x - b[0], pb.y - b[1], (int)s0, (int)s1);
			}
			if (type == PDF_ANNOT_FREE_TEXT)
			{
				const char *font = NULL;
				float size = 0, dc[4];
				int dn = 0;
				fz_try(CTX)
					pdf_annot_default_appearance(CTX, a, &font, &size, &dn, dc);
				fz_catch(CTX)
					size = 0;
				json_printf(CTX, buf, ",\"fs\":%g", size);
				put_color(CTX, buf, "tc", dn, dc);
			}
			fz_append_byte(CTX, buf, '}');
		}
		fz_append_byte(CTX, buf, ']');
		s = buffer_to_string(CTX, buf);
	}
	fz_always(CTX)
		fz_drop_buffer(CTX, buf);
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

static pdf_annot *find_annot(fz_context *ctx, pdf_page *page, int num)
{
	for (pdf_annot *a = pdf_first_annot(ctx, page); a; a = pdf_next_annot(ctx, a))
		if (pdf_to_num(ctx, pdf_annot_obj(ctx, a)) == num)
			return a;
	return NULL;
}

void fo_pdf_begin_op(fo_ctx *c, fo_doc *d, const char *name)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	fz_try(CTX)
		if (pdf)
			pdf_begin_operation(CTX, pdf, name);
	fz_catch(CTX)
		;
}

void fo_pdf_end_op(fo_ctx *c, fo_doc *d)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	fz_try(CTX)
		if (pdf)
			pdf_end_operation(CTX, pdf);
	fz_catch(CTX)
		;
}

void fo_pdf_abandon_op(fo_ctx *c, fo_doc *d)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	fz_try(CTX)
		if (pdf)
			abandon_step(CTX, pdf);
	fz_catch(CTX)
		;
}

/* Creates an annotation of the given type ("Highlight", "Ink", "FreeText"…).
 * Returns its object number, or -1. */
int fo_annot_create(fo_ctx *c, fo_page *p, const char *type, const char *author)
{
	pdf_page *page = pdf_page_from_fz_page(CTX, (fz_page *)p);
	int num = -1;
	if (!page)
		return -1;
	fz_try(CTX)
	{
		enum pdf_annot_type t = pdf_annot_type_from_string(CTX, type);
		pdf_annot *a;
		if (t == PDF_ANNOT_UNKNOWN)
			fz_throw(CTX, FZ_ERROR_ARGUMENT, "unknown annotation type %s", type);
		a = pdf_create_annot(CTX, page, t);
		if (author && *author && pdf_annot_has_author(CTX, a))
			pdf_set_annot_author(CTX, a, author);
		pdf_set_annot_modification_date(CTX, a, time(NULL));
		num = pdf_to_num(CTX, pdf_annot_obj(CTX, a));
		pdf_drop_annot(CTX, a);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return num;
}

#define WITH_ANNOT(body) \
	pdf_page *page = pdf_page_from_fz_page(CTX, (fz_page *)p); \
	if (!page) \
		return -1; \
	fz_try(CTX) \
	{ \
		pdf_annot *a = find_annot(CTX, page, num); \
		if (!a) \
			fz_throw(CTX, FZ_ERROR_ARGUMENT, "annotation not found"); \
		body; \
	} \
	fz_catch(CTX) \
	{ \
		FAIL(); \
		return -1; \
	} \
	return 0;

int fo_annot_delete(fo_ctx *c, fo_page *p, int num) { WITH_ANNOT(pdf_delete_annot(CTX, page, a)) }
int fo_annot_update(fo_ctx *c, fo_page *p, int num) { WITH_ANNOT(pdf_update_annot(CTX, a)) }
int fo_annot_set_rect(fo_ctx *c, fo_page *p, int num, const float *r) { WITH_ANNOT(pdf_set_annot_rect(CTX, a, fz_make_rect(r[0], r[1], r[2], r[3]))) }
int fo_annot_set_color(fo_ctx *c, fo_page *p, int num, int n, const float *rgb) { WITH_ANNOT(pdf_set_annot_color(CTX, a, n, rgb)) }
int fo_annot_set_interior(fo_ctx *c, fo_page *p, int num, int n, const float *rgb) { WITH_ANNOT(pdf_set_annot_interior_color(CTX, a, n, rgb)) }
int fo_annot_set_opacity(fo_ctx *c, fo_page *p, int num, float o) { WITH_ANNOT(pdf_set_annot_opacity(CTX, a, o)) }
int fo_annot_set_border(fo_ctx *c, fo_page *p, int num, float w) { WITH_ANNOT(pdf_set_annot_border_width(CTX, a, w)) }
int fo_annot_set_contents(fo_ctx *c, fo_page *p, int num, const char *text)
{
	WITH_ANNOT({ pdf_set_annot_contents(CTX, a, text); pdf_set_annot_modification_date(CTX, a, time(NULL)); })
}
int fo_annot_set_icon(fo_ctx *c, fo_page *p, int num, const char *name) { WITH_ANNOT(pdf_set_annot_icon_name(CTX, a, name)) }

int fo_annot_set_quads(fo_ctx *c, fo_page *p, int num, const float *q, int n)
{
	WITH_ANNOT({
		fz_quad *qv = fz_malloc_array(CTX, n > 0 ? n : 1, fz_quad);
		for (int i = 0; i < n; i++)
		{
			const float *v = q + 8 * i;
			qv[i].ul = fz_make_point(v[0], v[1]);
			qv[i].ur = fz_make_point(v[2], v[3]);
			qv[i].ll = fz_make_point(v[4], v[5]);
			qv[i].lr = fz_make_point(v[6], v[7]);
		}
		fz_try(CTX)
			pdf_set_annot_quad_points(CTX, a, n, qv);
		fz_always(CTX)
			fz_free(CTX, qv);
		fz_catch(CTX)
			fz_rethrow(CTX);
	})
}

int fo_annot_set_ink(fo_ctx *c, fo_page *p, int num, const int *counts, int nstrokes, const float *pts)
{
	WITH_ANNOT({
		int total = 0;
		fz_point *v;
		for (int i = 0; i < nstrokes; i++)
			total += counts[i];
		v = fz_malloc_array(CTX, total > 0 ? total : 1, fz_point);
		for (int i = 0; i < total; i++)
			v[i] = fz_make_point(pts[2 * i], pts[2 * i + 1]);
		fz_try(CTX)
			pdf_set_annot_ink_list(CTX, a, nstrokes, counts, v);
		fz_always(CTX)
			fz_free(CTX, v);
		fz_catch(CTX)
			fz_rethrow(CTX);
	})
}

int fo_annot_set_line(fo_ctx *c, fo_page *p, int num, const float *ab, int start, int end)
{
	WITH_ANNOT({
		pdf_set_annot_line(CTX, a, fz_make_point(ab[0], ab[1]), fz_make_point(ab[2], ab[3]));
		pdf_set_annot_line_ending_styles(CTX, a, (enum pdf_line_ending)start, (enum pdf_line_ending)end);
	})
}

int fo_annot_set_font(fo_ctx *c, fo_page *p, int num, const char *font, float size, const float *rgb)
{
	WITH_ANNOT(pdf_set_annot_default_appearance(CTX, a, font, size, 3, rgb))
}

/* A picture (signature, image stamp) from PNG/JPEG bytes. */
int fo_annot_set_image(fo_ctx *c, fo_page *p, int num, const unsigned char *data, size_t len)
{
	WITH_ANNOT({
		fz_buffer *buf = fz_new_buffer_from_copied_data(CTX, data, len);
		fz_image *img = NULL;
		fz_var(img);
		fz_try(CTX)
		{
			img = fz_new_image_from_buffer(CTX, buf);
			pdf_set_annot_stamp_image(CTX, a, img);
		}
		fz_always(CTX)
		{
			fz_drop_image(CTX, img);
			fz_drop_buffer(CTX, buf);
		}
		fz_catch(CTX)
			fz_rethrow(CTX);
	})
}

/* Every annotation in the document, without loading pages (for the comments list):
 * [{"p":page,"n":objnum,"t":type,"text","author","date"}] */
char *fo_doc_annots_json(fo_ctx *c, fo_doc *d)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	fz_buffer *buf = NULL;
	char *s = NULL;
	fz_var(buf);
	if (!pdf)
		return fz_strdup(CTX, "[]");
	fz_try(CTX)
	{
		int n = pdf_count_pages(CTX, pdf), first = 1;
		buf = fz_new_buffer(CTX, 1024);
		fz_append_byte(CTX, buf, '[');
		for (int i = 0; i < n; i++)
		{
			pdf_obj *annots = pdf_dict_get(CTX, pdf_lookup_page_obj(CTX, pdf, i), PDF_NAME(Annots));
			int k, m = pdf_array_len(CTX, annots);
			for (k = 0; k < m; k++)
			{
				pdf_obj *a = pdf_array_get(CTX, annots, k);
				pdf_obj *st = pdf_dict_get(CTX, a, PDF_NAME(Subtype));
				const char *name = pdf_to_name(CTX, st);
				if (!*name || pdf_name_eq(CTX, st, PDF_NAME(Popup)) || pdf_name_eq(CTX, st, PDF_NAME(Widget)) || pdf_name_eq(CTX, st, PDF_NAME(Link)))
					continue;
				if (!first)
					fz_append_byte(CTX, buf, ',');
				first = 0;
				fz_append_printf(CTX, buf, "{\"p\":%d,\"n\":%d,\"t\":", i, pdf_to_num(CTX, a));
				json_str(CTX, buf, name);
				fz_append_string(CTX, buf, ",\"text\":");
				json_str(CTX, buf, pdf_dict_get_text_string(CTX, a, PDF_NAME(Contents)));
				fz_append_string(CTX, buf, ",\"author\":");
				json_str(CTX, buf, pdf_dict_get_text_string(CTX, a, PDF_NAME(T)));
				{
					char tmp[32];
					snprintf(tmp, sizeof tmp, "%lld", (long long)pdf_dict_get_date(CTX, a, PDF_NAME(M)));
					fz_append_printf(CTX, buf, ",\"date\":%s}", tmp);
				}
			}
		}
		fz_append_byte(CTX, buf, ']');
		s = buffer_to_string(CTX, buf);
	}
	fz_always(CTX)
		fz_drop_buffer(CTX, buf);
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

/* ---------------------------------------------------------------- page edits and saving */

/* A small growable set of object numbers. */
typedef struct { int *v; int n, cap; } num_set;

static int num_set_has(const num_set *s, int x)
{
	for (int i = 0; i < s->n; i++)
		if (s->v[i] == x)
			return 1;
	return 0;
}

static void num_set_add(fz_context *ctx, num_set *s, int x)
{
	if (num_set_has(s, x))
		return;
	if (s->n == s->cap)
	{
		s->cap = s->cap ? s->cap * 2 : 32;
		s->v = fz_realloc_array(ctx, s->v, s->cap, int);
	}
	s->v[s->n++] = x;
}

/* A page's label: style (/D, /R, /r, /A, /a or none), prefix and number. */
typedef struct
{
	pdf_obj *style;
	const char *prefix;
	int value;
	int range;  /* which of the document's label ranges the page is in (-1: none) */
	int first;  /* the number that range starts at */
} page_label;

/* Collects the ranges of a page label number tree, in page order. */
static void label_ranges(fz_context *ctx, pdf_obj *node, pdf_obj *starts, pdf_obj *dicts, int depth)
{
	pdf_obj *nums = pdf_dict_get(ctx, node, PDF_NAME(Nums));
	pdf_obj *kids = pdf_dict_get(ctx, node, PDF_NAME(Kids));
	if (depth > 32)
		return;
	for (int i = 0; i + 1 < pdf_array_len(ctx, nums); i += 2)
	{
		pdf_array_push(ctx, starts, pdf_array_get(ctx, nums, i));
		pdf_array_push(ctx, dicts, pdf_array_get(ctx, nums, i + 1));
	}
	for (int i = 0; i < pdf_array_len(ctx, kids); i++)
		label_ranges(ctx, pdf_array_get(ctx, kids, i), starts, dicts, depth + 1);
}

/* Every page's label from the document's /PageLabels tree. */
static page_label *read_labels(fz_context *ctx, pdf_document *doc, pdf_obj *tree, int n)
{
	page_label *out = fz_calloc(ctx, n > 0 ? n : 1, sizeof *out);
	pdf_obj *starts = NULL, *dicts = NULL;
	fz_var(starts);
	fz_var(dicts);
	fz_try(ctx)
	{
		starts = pdf_new_array(ctx, doc, 8);
		dicts = pdf_new_array(ctx, doc, 8);
		label_ranges(ctx, tree, starts, dicts, 0);
		for (int i = 0; i < n; i++)
		{
			int r = -1;
			for (int k = 0; k < pdf_array_len(ctx, starts); k++)
				if (pdf_array_get_int(ctx, starts, k) <= i)
					r = k;
			out[i].prefix = "";
			out[i].value = i + 1;
			out[i].range = r;
			out[i].first = 1;
			if (r >= 0)
			{
				pdf_obj *d = pdf_array_get(ctx, dicts, r);
				pdf_obj *st = pdf_dict_get(ctx, d, PDF_NAME(St));
				out[i].style = pdf_dict_get(ctx, d, PDF_NAME(S));
				out[i].prefix = pdf_dict_get_text_string(ctx, d, PDF_NAME(P));
				out[i].first = st ? pdf_to_int(ctx, st) : 1;
				out[i].value = out[i].first + i - pdf_array_get_int(ctx, starts, r);
			}
		}
	}
	fz_always(ctx)
	{
		pdf_drop_obj(ctx, starts);
		pdf_drop_obj(ctx, dicts);
	}
	fz_catch(ctx)
	{
		fz_free(ctx, out);
		fz_rethrow(ctx);
	}
	return out;
}

/* Page labels for the new page order: a page from the same range of labels as
 * the one before it continues its numbering (so deleting page 5 of 1…10 gives
 * 1…9, and front matter in i, ii, iii stays apart); pages added from other
 * files continue the page before them. A page from another range starts that
 * range's numbering again, also when its style and prefix are the same as the
 * range before (two reports in one file, each numbered from 1, stay two: by
 * style alone the second ran on as 50, 51, 52 once any page was moved or deleted).
 * Coming back to a range (a page of another one was moved into it) carries on
 * from the last page shown of it: 1, 2, 3, ii, 4, 5. */
static void write_labels(fz_context *ctx, pdf_obj *root, const page_label *old, int file_pages, const int *order, int count)
{
	pdf_obj *tree = pdf_dict_put_dict(ctx, root, PDF_NAME(PageLabels), 1);
	pdf_obj *nums = pdf_dict_put_array(ctx, tree, PDF_NAME(Nums), 8);
	page_label prev = { NULL, "", 0, -1, 1 };
	/* Per range (the pages before any range count as one): the number its run began at, and the last one given. */
	struct { int seen, start, last; } *runs = NULL;
	int nruns = 1;
	for (int k = 0; k < count; k++)
		nruns = fz_maxi(nruns, old[order[k]].range + 2);
	runs = fz_calloc(ctx, nruns, sizeof *runs);
	fz_try(ctx)
	for (int k = 0; k < count; k++)
	{
		page_label l = old[order[k]];
		int own = l.value;
		int added = order[k] >= file_pages;
		int same = k > 0 && (added || (l.range == prev.range && pdf_name_eq(ctx, l.style, prev.style) && !strcmp(l.prefix, prev.prefix)));
		if (same)
		{
			l.style = prev.style;
			l.prefix = prev.prefix;
			l.value = prev.value + 1;
			l.range = prev.range;
			l.first = prev.first;
		}
		else
		{
			/* The first page shown of its range: the range's own first number. The first page of all keeps its own
			 * number (a file that starts at page 5 says so). A range come back to carries on, unless the page is
			 * from before the one it began at (page 7 moved to the very front, then 1, 2, 3). */
			int r = l.range + 1;
			pdf_obj *d;
			if (runs[r].seen && own >= runs[r].start)
				l.value = runs[r].last + 1;
			else
			{
				if (k > 0)
					l.value = l.first;
				runs[r].seen = 1;
				runs[r].start = l.value;
			}
			pdf_array_push_int(ctx, nums, k);
			d = pdf_array_push_dict(ctx, nums, 3);
			if (l.style)
				pdf_dict_put(ctx, d, PDF_NAME(S), l.style);
			if (l.prefix[0])
				pdf_dict_put_text_string(ctx, d, PDF_NAME(P), l.prefix);
			if (l.value != 1)
				pdf_dict_put_int(ctx, d, PDF_NAME(St), l.value);
		}
		runs[l.range + 1].last = l.value;
		prev = l;
	}
	fz_always(ctx)
		fz_free(ctx, runs);
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* A field (or any of its kids) has a widget on a kept page. Kids that don't are dropped. */
static int field_kept(fz_context *ctx, pdf_obj *field, const num_set *widgets, int depth)
{
	pdf_obj *kids = pdf_dict_get(ctx, field, PDF_NAME(Kids));
	int kept = num_set_has(widgets, pdf_to_num(ctx, field));
	if (depth > 32 || !pdf_is_array(ctx, kids))
		return kept;
	for (int i = pdf_array_len(ctx, kids) - 1; i >= 0; i--)
		if (!field_kept(ctx, pdf_array_get(ctx, kids, i), widgets, depth + 1))
			pdf_array_delete(ctx, kids, i);
	return kept || pdf_array_len(ctx, kids) > 0;
}

/* A page destination (explicit array, or an action going to one) on a kept page. */
static int dest_kept(fz_context *ctx, pdf_obj *dest, const num_set *pages)
{
	if (pdf_is_dict(ctx, dest))
	{
		if (!pdf_name_eq(ctx, pdf_dict_get(ctx, dest, PDF_NAME(S)), PDF_NAME(GoTo)))
			return 1;
		dest = pdf_dict_get(ctx, dest, PDF_NAME(D));
	}
	if (!pdf_is_array(ctx, dest))
		return 1; /* a named destination: kept or not with the Dests tree */
	return num_set_has(pages, pdf_to_num(ctx, pdf_array_get(ctx, dest, 0)));
}

/* pdf_rearrange_pages rebuilds the catalog with only a few entries, which
 * would lose the form, page labels, attachments, document scripts, metadata
 * and viewer settings. Puts them back, leaving out what only served dropped
 * pages (so a full rewrite doesn't keep those pages alive). */
static void restore_catalog(fz_context *ctx, pdf_document *doc, pdf_obj *old, const page_label *labels, int file_pages, const int *order, int count)
{
	pdf_obj *root = pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Root));
	int n = pdf_count_pages(ctx, doc);
	num_set pages = { 0 }, widgets = { 0 };
	fz_try(ctx)
	{
		for (int i = 0; i < n; i++)
		{
			pdf_obj *page = pdf_lookup_page_obj(ctx, doc, i);
			pdf_obj *annots = pdf_dict_get(ctx, page, PDF_NAME(Annots));
			num_set_add(ctx, &pages, pdf_to_num(ctx, page));
			for (int k = 0; k < pdf_array_len(ctx, annots); k++)
			{
				pdf_obj *a = pdf_array_get(ctx, annots, k);
				if (pdf_name_eq(ctx, pdf_dict_get(ctx, a, PDF_NAME(Subtype)), PDF_NAME(Widget)))
					num_set_add(ctx, &widgets, pdf_to_num(ctx, a));
			}
		}
		for (int i = 0; i < pdf_dict_len(ctx, old); i++)
		{
			pdf_obj *key = pdf_dict_get_key(ctx, old, i);
			pdf_obj *val = pdf_dict_get_val(ctx, old, i);
			/* What pdf_rearrange_pages rebuilt or dropped on purpose (bookmarks and
			 * destinations of deleted pages) stays as it left it. */
			if (pdf_dict_get(ctx, root, key) || pdf_name_eq(ctx, key, PDF_NAME(PageLabels)) || pdf_name_eq(ctx, key, PDF_NAME(Outlines))
				|| pdf_name_eq(ctx, key, PDF_NAME(Dests)) || pdf_name_eq(ctx, key, PDF_NAME(OCProperties))
				|| pdf_name_eq(ctx, key, PDF_NAME(StructTreeRoot)) || pdf_name_eq(ctx, key, PDF_NAME(Pages)))
				continue;
			if (pdf_name_eq(ctx, key, PDF_NAME(Names)))
			{
				/* Dests were rebuilt; the other name trees (attachments, scripts…) come back. */
				pdf_obj *names = pdf_dict_get(ctx, root, PDF_NAME(Names));
				for (int k = 0; k < pdf_dict_len(ctx, val); k++)
				{
					pdf_obj *tk = pdf_dict_get_key(ctx, val, k);
					if (pdf_name_eq(ctx, tk, PDF_NAME(Dests)))
						continue;
					if (!names)
						names = pdf_dict_put_dict(ctx, root, PDF_NAME(Names), 2);
					if (!pdf_dict_get(ctx, names, tk))
						pdf_dict_put(ctx, names, tk, pdf_dict_get_val(ctx, val, k));
				}
				continue;
			}
			if (!strcmp(pdf_to_name(ctx, key), "OpenAction") && !dest_kept(ctx, val, &pages))
				continue;
			if (pdf_name_eq(ctx, key, PDF_NAME(AcroForm)))
			{
				pdf_obj *fields = pdf_dict_get(ctx, val, PDF_NAME(Fields));
				pdf_obj *co = pdf_dict_get(ctx, val, PDF_NAME(CO));
				for (int k = pdf_array_len(ctx, fields) - 1; k >= 0; k--)
					if (!field_kept(ctx, pdf_array_get(ctx, fields, k), &widgets, 0))
						pdf_array_delete(ctx, fields, k);
				/* Calculation order: only fields still there. */
				for (int k = pdf_array_len(ctx, co) - 1; k >= 0; k--)
				{
					pdf_obj *f = pdf_array_get(ctx, co, k);
					if (!num_set_has(&widgets, pdf_to_num(ctx, f)) && !pdf_array_len(ctx, pdf_dict_get(ctx, f, PDF_NAME(Kids))))
						pdf_array_delete(ctx, co, k);
				}
			}
			pdf_dict_put(ctx, root, key, val);
		}
		if (pdf_dict_get(ctx, old, PDF_NAME(PageLabels)))
			write_labels(ctx, root, labels, file_pages, order, count);
	}
	fz_always(ctx)
	{
		fz_free(ctx, pages.v);
		fz_free(ctx, widgets.v);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* A page of its own like `page`, at the end of the document: its comments are copies, so that one page's can be changed
 * without the other's. (What it draws is shared: page edits put new content in, never change what's there. A form field
 * is one field, wherever it's shown, and stays shared too.) */
static void add_copy_of_page(fz_context *ctx, pdf_document *doc, int index)
{
	pdf_obj *page = pdf_lookup_page_obj(ctx, doc, index);
	pdf_obj *annots, *copy = NULL, *ref = NULL, *own = NULL, *list = NULL, *a = NULL;
	fz_var(copy);
	fz_var(ref);
	fz_var(own);
	fz_var(list);
	fz_var(a);
	fz_try(ctx)
	{
		int n;
		pdf_flatten_inheritable_page_items(ctx, page);
		copy = pdf_deep_copy_obj(ctx, pdf_resolve_indirect(ctx, page));
		/* Tags and article threads name the first one. */
		pdf_dict_del(ctx, copy, PDF_NAME(StructParents));
		pdf_dict_dels(ctx, copy, "B");
		pdf_dict_del(ctx, copy, PDF_NAME(Parent));
		annots = pdf_dict_get(ctx, page, PDF_NAME(Annots));
		n = pdf_array_len(ctx, annots);
		ref = pdf_add_object(ctx, doc, copy);
		if (n > 0)
		{
			static const char *const to[] = { "Popup", "IRT", "Parent" };
			own = pdf_new_dict(ctx, doc, n);
			list = pdf_new_array(ctx, doc, n);
			for (int i = 0; i < n; i++)
			{
				pdf_obj *old = pdf_array_get(ctx, annots, i);
				char key[16];
				if (!pdf_is_dict(ctx, old) || pdf_name_eq(ctx, pdf_dict_get(ctx, old, PDF_NAME(Subtype)), PDF_NAME(Widget)))
				{
					pdf_array_push(ctx, list, old);
					continue;
				}
				a = pdf_deep_copy_obj(ctx, pdf_resolve_indirect(ctx, old));
				pdf_dict_del(ctx, a, PDF_NAME(StructParent));
				pdf_dict_put(ctx, a, PDF_NAME(P), ref);
				{
					pdf_obj *r = pdf_add_object(ctx, doc, a);
					fz_try(ctx)
					{
						pdf_array_push(ctx, list, r);
						snprintf(key, sizeof key, "%d", pdf_to_num(ctx, old));
						if (pdf_is_indirect(ctx, old))
							pdf_dict_puts(ctx, own, key, r);
					}
					fz_always(ctx)
						pdf_drop_obj(ctx, r);
					fz_catch(ctx)
						fz_rethrow(ctx);
				}
				pdf_drop_obj(ctx, a);
				a = NULL;
			}
			/* A note's window, a reply's comment: the copies' own. */
			for (int i = 0; i < n; i++)
			{
				pdf_obj *x = pdf_array_get(ctx, list, i);
				if (!pdf_is_dict(ctx, x) || pdf_name_eq(ctx, pdf_dict_get(ctx, x, PDF_NAME(Subtype)), PDF_NAME(Widget)))
					continue;
				for (size_t k = 0; k < sizeof to / sizeof *to; k++)
				{
					char key[16];
					pdf_obj *there;
					snprintf(key, sizeof key, "%d", pdf_to_num(ctx, pdf_dict_gets(ctx, x, to[k])));
					there = pdf_dict_gets(ctx, own, key);
					if (there)
						pdf_dict_puts(ctx, x, to[k], there);
				}
			}
			pdf_dict_put(ctx, ref, PDF_NAME(Annots), list);
		}
		pdf_insert_page(ctx, doc, INT_MAX, ref);
	}
	fz_always(ctx)
	{
		pdf_drop_obj(ctx, a);
		pdf_drop_obj(ctx, list);
		pdf_drop_obj(ctx, own);
		pdf_drop_obj(ctx, ref);
		pdf_drop_obj(ctx, copy);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

int fo_pdf_apply_page_edits(fo_ctx *c, fo_doc *d, const int *rot, int npages, const int *order, int count, int file_pages)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	int identity = 1;
	pdf_obj *old = NULL;
	page_label *labels = NULL;
	int *from = NULL;
	if (!pdf)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return -1;
	}
	fz_var(from);
	fz_var(old);
	fz_var(labels);
	/* With the undo journal on, every change must be inside an operation. The
	 * document is reopened after saving, so this step is never undone. */
	pdf_begin_operation(CTX, pdf, "Page edits");
	fz_try(CTX)
	{
		int n = pdf_count_pages(CTX, pdf);
		if (npages != n)
			fz_throw(CTX, FZ_ERROR_ARGUMENT, "page count changed (%d vs %d)", npages, n);
		for (int i = 0; i < count; i++)
			if (order[i] < 0 || order[i] >= n)
				fz_throw(CTX, FZ_ERROR_ARGUMENT, "no page %d", order[i]);
		/* Rotations first: they refer to pages by their original position. */
		for (int i = 0; i < n; i++)
		{
			int extra = ((rot[i] % 360) + 360) % 360;
			if (extra)
			{
				pdf_obj *page = pdf_lookup_page_obj(CTX, pdf, i);
				int cur = pdf_to_int(CTX, pdf_dict_get_inheritable(CTX, page, PDF_NAME(Rotate)));
				pdf_dict_put_int(CTX, page, PDF_NAME(Rotate), (((cur + extra) % 360) + 360) % 360);
			}
		}
		if (count != n)
			identity = 0;
		for (int i = 0; identity && i < count; i++)
			if (order[i] != i)
				identity = 0;
		if (!identity)
		{
			pdf_obj *root = pdf_dict_get(CTX, pdf_trailer(CTX, pdf), PDF_NAME(Root));
			old = pdf_copy_dict(CTX, root);
			if (pdf_dict_get(CTX, old, PDF_NAME(PageLabels)))
				labels = read_labels(CTX, pdf, pdf_dict_get(CTX, old, PDF_NAME(PageLabels)), n);
			/* A page taken more than once: from the second time on, a page of its own. */
			from = fz_calloc(CTX, fz_maxi(count, 1) + n, sizeof *from);
			for (int i = 0, added = 0; i < count; i++)
			{
				int *seen = from + count;
				from[i] = order[i];
				if (seen[order[i]])
				{
					add_copy_of_page(CTX, pdf, order[i]);
					from[i] = n + added++;
				}
				seen[order[i]] = 1;
			}
			pdf_rearrange_pages(CTX, pdf, count, from, PDF_CLEAN_STRUCTURE_KEEP);
			restore_catalog(CTX, pdf, old, labels, file_pages, order, count);
		}
	}
	fz_always(CTX)
	{
		pdf_end_operation(CTX, pdf);
		pdf_drop_obj(CTX, old);
		fz_free(CTX, labels);
		fz_free(CTX, from);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}

int fo_pdf_can_save_incrementally(fo_ctx *c, fo_doc *d)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	int ok = 0;
	if (!pdf)
		return 0;
	fz_try(CTX)
		ok = pdf_can_be_saved_incrementally(CTX, pdf);
	fz_catch(CTX)
		ok = 0;
	return ok;
}

int fo_pdf_save(fo_ctx *c, fo_doc *d, const char *path, int incremental)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	pdf_write_options opts = pdf_default_write_options;
	int sections = -1;
	/* Compress streams that aren't yet (pictures and appearances we added).
	 * Streams that already are, such as scans, are copied as they are. */
	opts.do_compress = 1;
	opts.do_compress_images = 1;
	if (!pdf)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return -1;
	}
	if (incremental == 1)
		opts.do_incremental = 1;
	else if (incremental == 2)
	{
		/* A plain copy: no clean-up, so the document in memory is left as it is. MuPDF marks what it writes as
		 * saved; the changes are still the document's own (unsaved), so that's put back below. */
		sections = pdf->num_incremental_sections;
	}
	else
	{
		/* Full rewrite: drop objects no longer used (e.g. deleted pages).
		 * Existing streams are copied as they are, so scans aren't re-encoded. */
		opts.do_garbage = 1;
	}
	fz_try(CTX)
	{
		char *p = os_path(CTX, path);
		fz_try(CTX)
		{
			if (fd_path(p) >= 0)
			{
				fz_output *out = open_output_at(CTX, p, opts.do_incremental);
				fz_try(CTX)
				{
					pdf_write_document(CTX, pdf, out, &opts);
					fz_close_output(CTX, out);
				}
				fz_always(CTX)
					fz_drop_output(CTX, out);
				fz_catch(CTX)
					fz_rethrow(CTX);
			}
			else
				pdf_save_document(CTX, pdf, p, &opts);
		}
		fz_always(CTX)
			fz_free(CTX, p);
		fz_catch(CTX)
			fz_rethrow(CTX);
	}
	fz_catch(CTX)
	{
		if (sections >= 0)
			pdf->num_incremental_sections = sections;
		FAIL();
		return -1;
	}
	if (sections >= 0)
		pdf->num_incremental_sections = sections;
	return 0;
}

int fo_convert_to_pdf(fo_ctx *c, fo_doc *d, const char *path, const int *order, int count, const int *rot)
{
	return fo_write_document(c, d, path, "pdf", "", order, count, rot, NULL);
}

/* Writes the pages (in `order`, turned by `rot`) with one of MuPDF's document writers: "pdf", "docx", "txt"...
 * Fails with "stopped" at the next page once `stop` (may be NULL) is set. */
int fo_write_document(fo_ctx *c, fo_doc *d, const char *path, const char *format, const char *options, const int *order, int count, const int *rot, const volatile unsigned char *stop)
{
	fz_document_writer *w = NULL;
	fz_page *page = NULL;
	fz_var(w);
	fz_var(page);
	fz_try(CTX)
	{
	{
		char *p = os_path(CTX, path);
		fz_try(CTX)
			w = fd_path(p) >= 0 ? fz_new_document_writer_with_output(CTX, open_output_at(CTX, p, 0), format, options) : fz_new_document_writer(CTX, p, format, options);
		fz_always(CTX)
			fz_free(CTX, p);
		fz_catch(CTX)
			fz_rethrow(CTX);
	}
		for (int k = 0; k < count; k++)
		{
			fz_rect b, box;
			fz_matrix m;
			fz_device *dev;
			if (stop && *stop)
				fz_throw(CTX, FZ_ERROR_GENERIC, "stopped");
			page = fz_load_page(CTX, (fz_document *)d, order[k]);
			b = fz_bound_page(CTX, page);
			m = page_matrix(b, 1, rot ? rot[order[k]] : 0);
			box = fz_transform_rect(b, m);
			dev = fz_begin_page(CTX, w, box);
			fz_run_page(CTX, page, dev, m, NULL);
			fz_end_page(CTX, w);
			fz_drop_page(CTX, page);
			page = NULL;
		}
		fz_close_document_writer(CTX, w);
	}
	fz_always(CTX)
	{
		fz_drop_page(CTX, page);
		fz_drop_document_writer(CTX, w);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}

/* ---------------------------------------------------------------- inserting pages */

/* Link annotations that jump to a page of their own document: after copying,
 * that page isn't there (or is somewhere else). */
static int is_internal_link(fz_context *ctx, pdf_obj *annot)
{
	pdf_obj *a;
	if (!pdf_name_eq(ctx, pdf_dict_get(ctx, annot, PDF_NAME(Subtype)), PDF_NAME(Link)))
		return 0;
	if (pdf_dict_get(ctx, annot, PDF_NAME(Dest)))
		return 1;
	a = pdf_dict_get(ctx, annot, PDF_NAME(A));
	return pdf_name_eq(ctx, pdf_dict_get(ctx, a, PDF_NAME(S)), PDF_NAME(GoTo));
}

/* An action that jumps to a page of its own document (GoTo), itself or further down its chain of /Next. */
static int action_to_page(fz_context *ctx, pdf_obj *act, int depth)
{
	pdf_obj *next;
	if (depth > 8 || !pdf_is_dict(ctx, act))
		return 0;
	if (pdf_name_eq(ctx, pdf_dict_get(ctx, act, PDF_NAME(S)), PDF_NAME(GoTo)))
		return 1;
	next = pdf_dict_get(ctx, act, PDF_NAME(Next));
	if (pdf_is_array(ctx, next))
	{
		for (int i = 0; i < pdf_array_len(ctx, next); i++)
			if (action_to_page(ctx, pdf_array_get(ctx, next, i), depth + 1))
				return 1;
		return 0;
	}
	return action_to_page(ctx, next, depth + 1);
}

/* Takes off an annotation that isn't a link (a form button, a comment) what jumps to a page of the document it
 * comes from: copying it would bring that page along, and through the page every page of that file, so the
 * saved file was far bigger and still held the pages left out. The button stays; its jump doesn't (the page it
 * went to isn't there, or is somewhere else). */
static void cut_page_jumps(fz_context *ctx, pdf_obj *annot)
{
	pdf_obj *aa = pdf_dict_get(ctx, annot, PDF_NAME(AA));
	pdf_dict_del(ctx, annot, PDF_NAME(Dest));
	if (action_to_page(ctx, pdf_dict_get(ctx, annot, PDF_NAME(A)), 0))
		pdf_dict_del(ctx, annot, PDF_NAME(A));
	if (pdf_is_dict(ctx, aa))
		for (int i = pdf_dict_len(ctx, aa) - 1; i >= 0; i--)
			if (action_to_page(ctx, pdf_dict_get_val(ctx, aa, i), 0))
				pdf_dict_del(ctx, aa, pdf_dict_get_key(ctx, aa, i));
}

/* Where an internal link goes: the index in pages[] of its target page (with
 * the view in *view, a new array in dst without the page), or -1 when its
 * page isn't among those copied. */
static int link_target(fz_context *ctx, pdf_document *dst, pdf_document *src, pdf_obj *a, const int *pages, int count, pdf_obj **view)
{
	pdf_obj *dest = pdf_dict_get(ctx, a, PDF_NAME(Dest)), *first;
	int t;
	if (!dest)
		dest = pdf_dict_get(ctx, pdf_dict_get(ctx, a, PDF_NAME(A)), PDF_NAME(D));
	if (pdf_is_name(ctx, dest) || pdf_is_string(ctx, dest))
		dest = pdf_lookup_dest(ctx, src, dest);
	if (pdf_is_dict(ctx, dest))
		dest = pdf_dict_get(ctx, dest, PDF_NAME(D));
	if (!pdf_is_array(ctx, dest))
		return -1;
	first = pdf_array_get(ctx, dest, 0);
	t = pdf_is_int(ctx, first) ? pdf_to_int(ctx, first) : pdf_lookup_page_number(ctx, src, first);
	for (int k = 0; k < count; k++)
		if (pages[k] == t)
		{
			*view = pdf_new_array(ctx, dst, 4);
			for (int i = 1; i < pdf_array_len(ctx, dest); i++)
			{
				pdf_obj *v = pdf_array_get(ctx, dest, i);
				if (pdf_is_number(ctx, v))
					pdf_array_push_real(ctx, *view, pdf_to_real(ctx, v));
				else if (pdf_is_name(ctx, v))
					pdf_array_push(ctx, *view, v);
				else
					pdf_array_push(ctx, *view, PDF_NULL);
			}
			return k;
		}
	return -1;
}

/* Drops the kids of a form field that have no widget on the copied pages, so
 * copying the field doesn't pull in widgets (and through them, pages) from
 * the rest of the document. Returns 1 if the field is kept. */
static int prune_field(fz_context *ctx, pdf_obj *field, const num_set *keep, int depth)
{
	pdf_obj *kids = pdf_dict_get(ctx, field, PDF_NAME(Kids));
	int kept = num_set_has(keep, pdf_to_num(ctx, field));
	if (depth > 32 || !pdf_is_array(ctx, kids))
		return kept;
	for (int i = pdf_array_len(ctx, kids) - 1; i >= 0; i--)
		if (!prune_field(ctx, pdf_array_get(ctx, kids, i), keep, depth + 1))
			pdf_array_delete(ctx, kids, i);
	return kept || pdf_array_len(ctx, kids) > 0;
}

static pdf_obj *acroform(fz_context *ctx, pdf_document *doc, int create)
{
	pdf_obj *root = pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Root));
	pdf_obj *form = pdf_dict_get(ctx, root, PDF_NAME(AcroForm));
	if (!form && create)
		form = pdf_dict_put_dict(ctx, root, PDF_NAME(AcroForm), 4);
	return form;
}

/* Copies PDF pages with their annotations and form fields. */
static void insert_pdf_pages(fz_context *ctx, pdf_document *dst, pdf_document *src, const int *pages, int count)
{
	static pdf_obj * const copy_list[] = {
		PDF_NAME(Contents), PDF_NAME(Resources), PDF_NAME(MediaBox), PDF_NAME(CropBox), PDF_NAME(BleedBox),
		PDF_NAME(TrimBox), PDF_NAME(ArtBox), PDF_NAME(Rotate), PDF_NAME(UserUnit), PDF_NAME(Group),
	};
	int total = pdf_count_pages(ctx, src);
	int base = pdf_count_pages(ctx, dst);
	num_set widgets = { 0 }, tops = { 0 };
	pdf_graft_map *map = NULL;
	pdf_obj *page_dict = NULL, *ref = NULL, *annots = NULL, *field_objs = NULL, *links = NULL, *view = NULL;
	fz_var(links);
	fz_var(view);
	fz_var(map);
	fz_var(page_dict);
	fz_var(ref);
	fz_var(annots);
	fz_var(field_objs);
	fz_try(ctx)
	{
		/* Annotations point at their page (/P); copying one would copy that page
		 * too. src is a throwaway copy, so those links are cut here. */
		for (int i = 0; i < total; i++)
		{
			pdf_obj *list = pdf_dict_get(ctx, pdf_lookup_page_obj(ctx, src, i), PDF_NAME(Annots));
			for (int k = 0; k < pdf_array_len(ctx, list); k++)
			{
				pdf_obj *a = pdf_array_get(ctx, list, k);
				pdf_dict_del(ctx, a, PDF_NAME(P));
				pdf_dict_del(ctx, a, PDF_NAME(Popup));
			}
		}
		/* The fields that have widgets on the copied pages, trimmed to those widgets. */
		field_objs = pdf_new_array(ctx, src, 8);
		for (int k = 0; k < count; k++)
		{
			pdf_obj *list = pdf_dict_get(ctx, pdf_lookup_page_obj(ctx, src, pages[k]), PDF_NAME(Annots));
			for (int j = 0; j < pdf_array_len(ctx, list); j++)
			{
				pdf_obj *a = pdf_array_get(ctx, list, j), *top = a;
				if (!pdf_name_eq(ctx, pdf_dict_get(ctx, a, PDF_NAME(Subtype)), PDF_NAME(Widget)))
					continue;
				num_set_add(ctx, &widgets, pdf_to_num(ctx, a));
				for (int depth = 0; depth < 32 && pdf_dict_get(ctx, top, PDF_NAME(Parent)); depth++)
					top = pdf_dict_get(ctx, top, PDF_NAME(Parent));
				if (!num_set_has(&tops, pdf_to_num(ctx, top)))
				{
					num_set_add(ctx, &tops, pdf_to_num(ctx, top));
					pdf_array_push(ctx, field_objs, top);
				}
			}
		}
		for (int i = 0; i < pdf_array_len(ctx, field_objs); i++)
			prune_field(ctx, pdf_array_get(ctx, field_objs, i), &widgets, 0);

		map = pdf_new_graft_map(ctx, dst);
		/* Links to copied pages: (link, index in pages[], view) triples, pointed at the new pages at the end. */
		links = pdf_new_array(ctx, dst, 12);
		for (int k = 0; k < count; k++)
		{
			pdf_obj *from = pdf_lookup_page_obj(ctx, src, pages[k]);
			pdf_obj *list = pdf_dict_get(ctx, from, PDF_NAME(Annots));
			page_dict = pdf_new_dict(ctx, dst, 12);
			pdf_dict_put(ctx, page_dict, PDF_NAME(Type), PDF_NAME(Page));
			for (int i = 0; i < (int)nelem(copy_list); i++)
			{
				pdf_obj *obj = pdf_dict_get_inheritable(ctx, from, copy_list[i]);
				if (obj)
					pdf_dict_put_drop(ctx, page_dict, copy_list[i], pdf_graft_mapped_object(ctx, map, obj));
			}
			ref = pdf_add_object(ctx, dst, page_dict);
			if (pdf_array_len(ctx, list))
			{
				annots = pdf_new_array(ctx, dst, pdf_array_len(ctx, list));
				for (int j = 0; j < pdf_array_len(ctx, list); j++)
				{
					pdf_obj *a = pdf_array_get(ctx, list, j), *copy;
					int to = -1;
					if (pdf_name_eq(ctx, pdf_dict_get(ctx, a, PDF_NAME(Subtype)), PDF_NAME(Popup)))
						continue;
					if (is_internal_link(ctx, a))
					{
						/* Kept only if its page came along; its target is set once that page is in. */
						to = link_target(ctx, dst, src, a, pages, count, &view);
						if (to < 0)
							continue;
						pdf_dict_del(ctx, a, PDF_NAME(Dest));
						pdf_dict_del(ctx, a, PDF_NAME(A));
					}
					else
						cut_page_jumps(ctx, a);
					copy = pdf_graft_mapped_object(ctx, map, a);
					pdf_dict_put(ctx, copy, PDF_NAME(P), ref);
					if (to >= 0)
					{
						pdf_array_push(ctx, links, copy);
						pdf_array_push_int(ctx, links, to);
						pdf_array_push_drop(ctx, links, view);
						view = NULL;
					}
					pdf_array_push_drop(ctx, annots, copy);
				}
				pdf_dict_put(ctx, ref, PDF_NAME(Annots), annots);
				pdf_drop_obj(ctx, annots);
				annots = NULL;
			}
			pdf_insert_page(ctx, dst, -1, ref);
			pdf_drop_obj(ctx, ref);
			ref = NULL;
			pdf_drop_obj(ctx, page_dict);
			page_dict = NULL;
		}

		for (int i = 0; i + 2 < pdf_array_len(ctx, links); i += 3)
		{
			pdf_obj *v = pdf_array_get(ctx, links, i + 2);
			pdf_obj *dest = pdf_dict_put_array(ctx, pdf_array_get(ctx, links, i), PDF_NAME(Dest), 1 + pdf_array_len(ctx, v));
			pdf_array_push(ctx, dest, pdf_lookup_page_obj(ctx, dst, base + pdf_array_get_int(ctx, links, i + 1)));
			for (int k = 0; k < pdf_array_len(ctx, v); k++)
				pdf_array_push(ctx, dest, pdf_array_get(ctx, v, k));
		}

		/* Register the copied fields with this document's form. */
		if (pdf_array_len(ctx, field_objs))
		{
			pdf_obj *sform = acroform(ctx, src, 0);
			pdf_obj *form = acroform(ctx, dst, 1);
			pdf_obj *fields = pdf_dict_get(ctx, form, PDF_NAME(Fields));
			pdf_obj *sfonts = pdf_dict_getp(ctx, sform, "DR/Font");
			pdf_obj *da = pdf_dict_get(ctx, sform, PDF_NAME(DA));
			if (!pdf_is_array(ctx, fields))
				fields = pdf_dict_put_array(ctx, form, PDF_NAME(Fields), 8);
			for (int i = 0; i < pdf_array_len(ctx, field_objs); i++)
			{
				pdf_obj *copy = pdf_graft_mapped_object(ctx, map, pdf_array_get(ctx, field_objs, i));
				const char *name = pdf_dict_get_text_string(ctx, copy, PDF_NAME(T));
				fz_try(ctx)
				{
					/* A field with the same name would share its value: rename. */
					if (name[0])
					{
						char base[200], next[220];
						int taken = 1;
						fz_strlcpy(base, name, sizeof base);
						fz_strlcpy(next, base, sizeof next);
						for (int n = 2; taken && n < 10000; )
						{
							taken = 0;
							for (int f = 0; f < pdf_array_len(ctx, fields); f++)
								if (!strcmp(pdf_dict_get_text_string(ctx, pdf_array_get(ctx, fields, f), PDF_NAME(T)), next))
									taken = 1;
							if (taken)
								fz_snprintf(next, sizeof next, "%s_%d", base, n++);
						}
						if (strcmp(next, base))
							pdf_dict_put_text_string(ctx, copy, PDF_NAME(T), next);
					}
					if (da && !pdf_dict_get(ctx, copy, PDF_NAME(DA)))
						pdf_dict_put_drop(ctx, copy, PDF_NAME(DA), pdf_graft_mapped_object(ctx, map, da));
					pdf_array_push(ctx, fields, copy);
				}
				fz_always(ctx)
					pdf_drop_obj(ctx, copy);
				fz_catch(ctx)
					fz_rethrow(ctx);
			}
			/* Fonts the fields' text is drawn with. */
			if (pdf_is_dict(ctx, sfonts))
			{
				pdf_obj *dr = pdf_dict_get(ctx, form, PDF_NAME(DR));
				pdf_obj *fonts;
				if (!pdf_is_dict(ctx, dr))
					dr = pdf_dict_put_dict(ctx, form, PDF_NAME(DR), 1);
				fonts = pdf_dict_get(ctx, dr, PDF_NAME(Font));
				if (!pdf_is_dict(ctx, fonts))
					fonts = pdf_dict_put_dict(ctx, dr, PDF_NAME(Font), 4);
				for (int i = 0; i < pdf_dict_len(ctx, sfonts); i++)
				{
					pdf_obj *key = pdf_dict_get_key(ctx, sfonts, i);
					if (!pdf_dict_get(ctx, fonts, key))
						pdf_dict_put_drop(ctx, fonts, key, pdf_graft_mapped_object(ctx, map, pdf_dict_get_val(ctx, sfonts, i)));
				}
			}
			if (da && !pdf_dict_get(ctx, form, PDF_NAME(DA)))
				pdf_dict_put_drop(ctx, form, PDF_NAME(DA), pdf_graft_mapped_object(ctx, map, da));
		}
	}
	fz_always(ctx)
	{
		pdf_drop_obj(ctx, annots);
		pdf_drop_obj(ctx, ref);
		pdf_drop_obj(ctx, page_dict);
		pdf_drop_obj(ctx, field_objs);
		pdf_drop_obj(ctx, links);
		pdf_drop_obj(ctx, view);
		pdf_drop_graft_map(ctx, map);
		fz_free(ctx, widgets.v);
		fz_free(ctx, tops.v);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* Draws pages of any other format (pictures, EPUB, XPS…) into new PDF pages. */
static void insert_drawn_pages(fz_context *ctx, pdf_document *dst, fz_document *src, const int *pages, int count, const float fit[2])
{
	fz_page *page = NULL;
	fz_device *dev = NULL;
	pdf_obj *res = NULL, *ref = NULL;
	fz_buffer *contents = NULL;
	fz_var(page);
	fz_var(dev);
	fz_var(res);
	fz_var(ref);
	fz_var(contents);
	fz_try(ctx)
	{
		for (int k = 0; k < count; k++)
		{
			fz_rect b, box;
			fz_matrix m;
			float bw, bh;
			page = fz_load_page(ctx, src, pages[k]);
			b = fz_bound_page(ctx, page);
			bw = b.x1 - b.x0;
			bh = b.y1 - b.y0;
			m = fz_translate(-b.x0, -b.y0);
			box = fz_make_rect(0, 0, bw, bh);
			if (fit && fit[0] > 0 && fit[1] > 0 && bw > 0 && bh > 0)
			{
				/* The page turned to the picture's orientation, the picture centred in it. */
				float w = fit[0], h = fit[1], s;
				if ((bw > bh) != (w > h))
				{
					float t = w;
					w = h;
					h = t;
				}
				s = fz_min(w / bw, h / bh);
				m = fz_concat(m, fz_scale(s, s));
				m = fz_concat(m, fz_translate((w - bw * s) / 2, (h - bh * s) / 2));
				box = fz_make_rect(0, 0, w, h);
			}
			dev = pdf_page_write(ctx, dst, box, &res, &contents);
			fz_run_page(ctx, page, dev, m, NULL);
			fz_close_device(ctx, dev);
			fz_drop_device(ctx, dev);
			dev = NULL;
			ref = pdf_add_page(ctx, dst, box, 0, res, contents);
			pdf_insert_page(ctx, dst, -1, ref);
			pdf_drop_obj(ctx, ref);
			ref = NULL;
			pdf_drop_obj(ctx, res);
			res = NULL;
			fz_drop_buffer(ctx, contents);
			contents = NULL;
			fz_drop_page(ctx, page);
			page = NULL;
		}
	}
	fz_always(ctx)
	{
		fz_drop_device(ctx, dev);
		pdf_drop_obj(ctx, ref);
		pdf_drop_obj(ctx, res);
		fz_drop_buffer(ctx, contents);
		fz_drop_page(ctx, page);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

int fo_pdf_insert_pages(fo_ctx *c, fo_doc *d, fo_doc *s, const int *pages, int count, const float fit[2])
{
	pdf_document *dst = pdf_specifics(CTX, (fz_document *)d);
	pdf_document *src = pdf_specifics(CTX, (fz_document *)s);
	if (!dst)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return -1;
	}
	fz_try(CTX)
	{
		int n = fz_count_pages(CTX, (fz_document *)s);
		for (int k = 0; k < count; k++)
			if (pages[k] < 0 || pages[k] >= n)
				fz_throw(CTX, FZ_ERROR_ARGUMENT, "page %d is out of range", pages[k] + 1);
		if (src)
			insert_pdf_pages(CTX, dst, src, pages, count);
		else
			insert_drawn_pages(CTX, dst, (fz_document *)s, pages, count, fit);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return count;
}

int fo_pdf_insert_blank(fo_ctx *c, fo_doc *d, float w, float h, int count)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	pdf_obj *res = NULL, *ref = NULL;
	fz_buffer *contents = NULL;
	if (!pdf)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return -1;
	}
	fz_var(res);
	fz_var(ref);
	fz_var(contents);
	fz_try(CTX)
	{
		for (int k = 0; k < count; k++)
		{
			res = pdf_new_dict(CTX, pdf, 1);
			contents = fz_new_buffer(CTX, 1);
			ref = pdf_add_page(CTX, pdf, fz_make_rect(0, 0, w, h), 0, res, contents);
			pdf_insert_page(CTX, pdf, -1, ref);
			pdf_drop_obj(CTX, ref);
			ref = NULL;
			pdf_drop_obj(CTX, res);
			res = NULL;
			fz_drop_buffer(CTX, contents);
			contents = NULL;
		}
	}
	fz_always(CTX)
	{
		pdf_drop_obj(CTX, ref);
		pdf_drop_obj(CTX, res);
		fz_drop_buffer(CTX, contents);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return count;
}

fo_doc *fo_pdf_new(fo_ctx *c)
{
	pdf_document *pdf = NULL;
	fz_try(CTX)
		pdf = pdf_create_document(CTX);
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return (fo_doc *)pdf;
}

/* Adds an outline item as the last child of parent (the /Outlines root or an
 * item). New items are closed; the root counts its visible children. */
static pdf_obj *outline_add(fz_context *ctx, pdf_document *doc, pdf_obj *parent, int is_root, const char *title, int page, float y)
{
	pdf_obj *item = pdf_add_new_dict(ctx, doc, 6);
	pdf_obj *last = pdf_dict_get(ctx, parent, PDF_NAME(Last));
	fz_try(ctx)
	{
		pdf_dict_put_text_string(ctx, item, PDF_NAME(Title), title ? title : "");
		pdf_dict_put(ctx, item, PDF_NAME(Parent), parent);
		if (page >= 0)
		{
			pdf_obj *pobj = pdf_lookup_page_obj(ctx, doc, page);
			fz_rect mb = pdf_to_rect(ctx, pdf_dict_get_inheritable(ctx, pobj, PDF_NAME(MediaBox)));
			pdf_obj *dest = pdf_dict_put_array(ctx, item, PDF_NAME(Dest), 5);
			pdf_array_push(ctx, dest, pobj);
			pdf_array_push(ctx, dest, PDF_NAME(XYZ));
			pdf_array_push(ctx, dest, PDF_NULL);
			if (y > 0 && y < mb.y1 - mb.y0)
				pdf_array_push_real(ctx, dest, mb.y1 - y);
			else
				pdf_array_push(ctx, dest, PDF_NULL);
			pdf_array_push(ctx, dest, PDF_NULL);
		}
		if (last)
		{
			pdf_dict_put(ctx, last, PDF_NAME(Next), item);
			pdf_dict_put(ctx, item, PDF_NAME(Prev), last);
		}
		else
			pdf_dict_put(ctx, parent, PDF_NAME(First), item);
		pdf_dict_put(ctx, parent, PDF_NAME(Last), item);
		pdf_dict_put_int(ctx, parent, PDF_NAME(Count), pdf_dict_get_int(ctx, parent, PDF_NAME(Count)) + (is_root ? 1 : -1));
	}
	fz_catch(ctx)
	{
		pdf_drop_obj(ctx, item);
		fz_rethrow(ctx);
	}
	return item;
}

/* Where a source outline entry lands: its page in the new document, or -1. */
static int outline_target(fz_context *ctx, fz_document *src, fz_outline *o, const int *map, int n)
{
	int p;
	if (!o->uri && o->page.page < 0)
		return -1;
	p = fz_page_number_from_location(ctx, src, o->page);
	return p >= 0 && p < n ? map[p] : -1;
}

/* The first kept page among an entry's descendants, or -1. */
static int first_kept_target(fz_context *ctx, fz_document *src, fz_outline *o, const int *map, int n, int depth)
{
	for (; o && depth < 32; o = o->next)
	{
		int t = outline_target(ctx, src, o, map, n);
		if (t < 0)
			t = first_kept_target(ctx, src, o->down, map, n, depth + 1);
		if (t >= 0)
			return t;
	}
	return -1;
}

/* Copies source outline entries whose pages were kept. An entry whose own page
 * was left out stays if something under it was kept (it then goes there). */
static void copy_outline(fz_context *ctx, pdf_document *dst, pdf_obj *parent, int is_root, fz_document *src, fz_outline *o, const int *map, int n, int depth)
{
	for (; o && depth < 32; o = o->next)
	{
		int t = outline_target(ctx, src, o, map, n);
		float y = o->y;
		pdf_obj *item;
		if (t < 0)
		{
			t = first_kept_target(ctx, src, o->down, map, n, depth + 1);
			y = 0;
		}
		if (t < 0)
			continue;
		item = outline_add(ctx, dst, parent, is_root, o->title, t, y);
		fz_try(ctx)
			copy_outline(ctx, dst, item, 0, src, o->down, map, n, depth + 1);
		fz_always(ctx)
			pdf_drop_obj(ctx, item);
		fz_catch(ctx)
			fz_rethrow(ctx);
	}
}

int fo_pdf_outline_group(fo_ctx *c, fo_doc *d, fo_doc *s, const char *title, int base, const int *pages, int count)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	fz_outline *outline = NULL;
	int *map = NULL;
	pdf_obj *group = NULL;
	if (!pdf)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return -1;
	}
	fz_var(outline);
	fz_var(map);
	fz_var(group);
	fz_try(CTX)
	{
		pdf_obj *root = pdf_dict_get(CTX, pdf_trailer(CTX, pdf), PDF_NAME(Root));
		pdf_obj *outlines = pdf_dict_get(CTX, root, PDF_NAME(Outlines));
		int n = fz_count_pages(CTX, (fz_document *)s);
		map = fz_malloc_array(CTX, n > 0 ? n : 1, int);
		for (int i = 0; i < n; i++)
			map[i] = -1;
		for (int k = count - 1; k >= 0; k--)
			if (pages[k] >= 0 && pages[k] < n)
				map[pages[k]] = base + k;
		if (!outlines)
		{
			outlines = pdf_add_new_dict(CTX, pdf, 4);
			pdf_dict_put(CTX, outlines, PDF_NAME(Type), PDF_NAME(Outlines));
			pdf_dict_put(CTX, root, PDF_NAME(Outlines), outlines);
			pdf_drop_obj(CTX, outlines);
		}
		group = outline_add(CTX, pdf, outlines, 1, title, count ? base : -1, 0);
		fz_try(CTX)
			outline = fz_load_outline(CTX, (fz_document *)s);
		fz_catch(CTX)
			outline = NULL; /* a broken outline just isn't copied */
		copy_outline(CTX, pdf, group, 0, (fz_document *)s, outline, map, n, 0);
	}
	fz_always(CTX)
	{
		pdf_drop_obj(CTX, group);
		fz_drop_outline(CTX, outline);
		fz_free(CTX, map);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}

/* ---------------------------------------------------------------- splitting by size */

typedef struct
{
	pdf_document *doc;
	int *page_stamp, *part_stamp; /* per object number: last page / part that counted it */
	int n, page, part;
	int64_t added;
} size_walk;

/* Adds the bytes of objects a page uses that its part doesn't have yet. Other
 * pages (reached through links, parents or annotations' /P) are not followed. */
static void walk_size(fz_context *ctx, size_walk *w, pdf_obj *o, int depth)
{
	if (depth > 64 || !o)
		return;
	if (pdf_is_indirect(ctx, o))
	{
		int num = pdf_to_num(ctx, o);
		if (num <= 0 || num >= w->n || w->page_stamp[num] == w->page)
			return;
		w->page_stamp[num] = w->page;
		if (w->part_stamp[num] != w->part)
		{
			w->part_stamp[num] = w->part;
			w->added += 40; /* object header and xref entry */
			if (pdf_is_stream(ctx, o))
				w->added += pdf_dict_get_int(ctx, o, PDF_NAME(Length));
		}
		if (depth > 0 && pdf_name_eq(ctx, pdf_dict_get(ctx, o, PDF_NAME(Type)), PDF_NAME(Page)))
			return;
	}
	if (pdf_is_dict(ctx, o))
	{
		for (int i = 0; i < pdf_dict_len(ctx, o); i++)
		{
			pdf_obj *key = pdf_dict_get_key(ctx, o, i);
			if (pdf_name_eq(ctx, key, PDF_NAME(Parent)) || pdf_name_eq(ctx, key, PDF_NAME(P)))
				continue;
			walk_size(ctx, w, pdf_dict_get_val(ctx, o, i), depth + 1);
		}
	}
	else if (pdf_is_array(ctx, o))
	{
		for (int i = 0; i < pdf_array_len(ctx, o); i++)
			walk_size(ctx, w, pdf_array_get(ctx, o, i), depth + 1);
	}
}

int fo_pdf_split_by_size(fo_ctx *c, fo_doc *d, const int *order, int count, double max_bytes, int *starts)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	size_walk w = { 0 };
	int parts = 0;
	if (!pdf)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return -1;
	}
	fz_var(w);
	fz_try(CTX)
	{
		int64_t part_bytes = 0;
		w.doc = pdf;
		w.n = pdf_xref_len(CTX, pdf);
		w.page_stamp = fz_calloc(CTX, w.n, sizeof(int));
		w.part_stamp = fz_calloc(CTX, w.n, sizeof(int));
		w.part = 1;
		for (int k = 0; k < count; k++)
		{
			w.page = k + 1;
			w.added = 0;
			walk_size(CTX, &w, pdf_lookup_page_obj(CTX, pdf, order[k]), 0);
			if (k > 0 && part_bytes > 0 && part_bytes + w.added > max_bytes)
			{
				/* Start a new part with this page: count it again from scratch. */
				starts[parts++] = k;
				w.part++;
				w.page = count + k + 1;
				w.added = 0;
				walk_size(CTX, &w, pdf_lookup_page_obj(CTX, pdf, order[k]), 0);
				part_bytes = 0;
			}
			else if (k == 0)
				starts[parts++] = 0;
			part_bytes += w.added;
		}
	}
	fz_always(CTX)
	{
		fz_free(CTX, w.page_stamp);
		fz_free(CTX, w.part_stamp);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return parts;
}

/* ---------------------------------------------------------------- page size (crop and resize) */

/* Where the page's content is: the box around everything drawn (page
 * coordinates, relative to its top-left), or an empty box on a blank page. */
int fo_page_content_box(fo_ctx *c, fo_page *p, float out[4])
{
	fz_rect r = fz_empty_rect;
	fz_device *dev = NULL;
	fz_var(dev);
	fz_try(CTX)
	{
		fz_rect b = fz_bound_page(CTX, (fz_page *)p);
		dev = fz_new_bbox_device(CTX, &r);
		fz_run_page(CTX, (fz_page *)p, dev, fz_translate(-b.x0, -b.y0), NULL);
		fz_close_device(CTX, dev);
		r = fz_intersect_rect(r, fz_make_rect(0, 0, b.x1 - b.x0, b.y1 - b.y0));
	}
	fz_always(CTX)
		fz_drop_device(CTX, dev);
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	out[0] = r.x0;
	out[1] = r.y0;
	out[2] = r.x1;
	out[3] = r.y1;
	return fz_is_empty_rect(r) ? 0 : 1;
}

/* Transforms a flat array of x, y pairs in place. */
static void transform_points(fz_context *ctx, pdf_obj *arr, fz_matrix m)
{
	for (int i = 0; i + 1 < pdf_array_len(ctx, arr); i += 2)
	{
		fz_point p = fz_transform_point(fz_make_point(pdf_array_get_real(ctx, arr, i), pdf_array_get_real(ctx, arr, i + 1)), m);
		pdf_array_put_real(ctx, arr, i, p.x);
		pdf_array_put_real(ctx, arr, i + 1, p.y);
	}
}

/* Moves an annotation's geometry (PDF user space) with the page's content. */
static void transform_annot_obj(fz_context *ctx, pdf_obj *obj, fz_matrix m)
{
	pdf_obj *ink = pdf_dict_get(ctx, obj, PDF_NAME(InkList));
	pdf_dict_put_rect(ctx, obj, PDF_NAME(Rect), fz_transform_rect(pdf_dict_get_rect(ctx, obj, PDF_NAME(Rect)), m));
	transform_points(ctx, pdf_dict_get(ctx, obj, PDF_NAME(QuadPoints)), m);
	transform_points(ctx, pdf_dict_get(ctx, obj, PDF_NAME(Vertices)), m);
	transform_points(ctx, pdf_dict_get(ctx, obj, PDF_NAME(L)), m);
	transform_points(ctx, pdf_dict_get(ctx, obj, PDF_NAME(CL)), m);
	for (int i = 0; i < pdf_array_len(ctx, ink); i++)
		transform_points(ctx, pdf_array_get(ctx, ink, i), m);
}

/* Kinds whose look MuPDF draws itself are redrawn after moving; others
 * (stamps, pictures) keep theirs, which viewers fit to the new rectangle. */
static void redraw_moved(fz_context *ctx, pdf_annot *a)
{
	switch (pdf_annot_type(ctx, a))
	{
	case PDF_ANNOT_HIGHLIGHT: case PDF_ANNOT_UNDERLINE: case PDF_ANNOT_STRIKE_OUT: case PDF_ANNOT_SQUIGGLY:
	case PDF_ANNOT_INK: case PDF_ANNOT_SQUARE: case PDF_ANNOT_CIRCLE: case PDF_ANNOT_LINE:
	case PDF_ANNOT_POLYGON: case PDF_ANNOT_POLY_LINE: case PDF_ANNOT_FREE_TEXT: case PDF_ANNOT_WIDGET:
		pdf_dirty_annot(ctx, a);
		pdf_update_annot(ctx, a);
		break;
	default:
		break;
	}
}

/* Appends a page's content streams, one after the other, to buf. */
static void append_contents(fz_context *ctx, fz_buffer *buf, pdf_obj *contents)
{
	if (pdf_is_array(ctx, contents))
	{
		for (int i = 0; i < pdf_array_len(ctx, contents); i++)
			append_contents(ctx, buf, pdf_array_get(ctx, contents, i));
		return;
	}
	if (pdf_is_stream(ctx, contents))
	{
		fz_buffer *b = pdf_load_stream(ctx, contents);
		fz_try(ctx)
		{
			fz_append_buffer(ctx, buf, b);
			fz_append_byte(ctx, buf, '\n');
		}
		fz_always(ctx)
			fz_drop_buffer(ctx, b);
		fz_catch(ctx)
			fz_rethrow(ctx);
	}
}

/* A w×h RGB picture from pixels of pix (x0, y0 with steps dx, dy per column / row). */
static pdf_obj *strip_image(fz_context *ctx, pdf_document *doc, fz_pixmap *pix, int x0, int y0, int w, int h)
{
	fz_pixmap *strip = fz_new_pixmap(ctx, fz_device_rgb(ctx), w, h, NULL, 0);
	fz_image *img = NULL;
	pdf_obj *ref = NULL;
	fz_var(img);
	fz_try(ctx)
	{
		for (int y = 0; y < h; y++)
			for (int x = 0; x < w; x++)
			{
				int sx = fz_clampi(x0 + x, 0, pix->w - 1), sy = fz_clampi(y0 + y, 0, pix->h - 1);
				memcpy(strip->samples + y * strip->stride + x * 3, pix->samples + sy * pix->stride + sx * pix->n, 3);
			}
		img = fz_new_image_from_pixmap(ctx, strip, NULL);
		ref = pdf_add_image(ctx, doc, img);
	}
	fz_always(ctx)
	{
		fz_drop_image(ctx, img);
		fz_drop_pixmap(ctx, strip);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
	return ref;
}

static void put_color_rect(fz_context *ctx, fz_buffer *buf, const unsigned char *rgb, fz_rect r)
{
	if (r.x1 - r.x0 < 0.01f || r.y1 - r.y0 < 0.01f)
		return;
	fz_append_printf(ctx, buf, "%g %g %g rg %g %g %g %g re f\n", rgb[0] / 255.0f, rgb[1] / 255.0f, rgb[2] / 255.0f, r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0);
}

static int pix_lum(const unsigned char *q)
{
	return (q[0] * 3 + q[1] * 6 + q[2]) / 10;
}

/* The new margins filled with the page's own paper: patches of blank paper (no ink, close to the paper's colour)
 * from near the content's edges, laid at random over the margins, each pixel a blend of the four patches over it,
 * and faded into the softened edge of the content near it so there's no seam. `src` is the content rendered
 * (crop rect x0..x1, y0..y1 inclusive, k pixels per point of the crop), placed at scale s into `placed` (PDF
 * space) on a W x H page. A picture of the whole page (only its margins are seen), or NULL when the content has no
 * blank paper to take patches from (text up to its edges: the edges are stretched instead). */
static pdf_obj *paper_texture(fz_context *ctx, pdf_document *doc, fz_pixmap *src, int x0, int y0, int x1, int y1, float k, float s,
	float W, float H, fz_rect placed)
{
	float per = k / s, kk = fz_min(per, 2400.0f / fz_max(W, H)), ratio = per / kk;
	int ow = (int)ceilf(W * kk), oh = (int)ceilf(H * kk), cw = x1 - x0 + 1, ch = y1 - y0 + 1, n = 0, hist[256] = { 0 }, total = 0, L = 0;
	float cx0 = placed.x0 * kk, cy0 = (H - placed.y1) * kk, cx1 = placed.x1 * kk, cy1 = (H - placed.y0) * kk;
	int band = fz_maxi(3, fz_mini(cw, ch) / 12), P, G, Ps, gw, gh;
	long paper[3] = { 0, 0, 0 }, pn = 0;
	unsigned char pc[3];
	int (*cand)[2] = NULL;
	int *assign = NULL;
	fz_pixmap *out = NULL;
	fz_buffer *jpeg = NULL;
	fz_image *img = NULL;
	pdf_obj *ref = NULL;
	unsigned int seed = 12345;
	if (cw < 16 || ch < 16 || ow < 2 || oh < 2)
		return NULL;
	#define SRC(xx, yy) (src->samples + (size_t)fz_clampi(yy, 0, src->h - 1) * src->stride + (size_t)fz_clampi(xx, 0, src->w - 1) * src->n)
	#define IN_BAND(xx, yy) ((xx) - x0 < band || x1 - (xx) < band || (yy) - y0 < band || y1 - (yy) < band)
	/* The paper's lightness: the 80th percentile of the edge band (ink is darker), and its colour. */
	for (int y = y0; y <= y1; y += 2)
		for (int x = x0; x <= x1; x += 2)
			if (IN_BAND(x, y))
				hist[pix_lum(SRC(x, y))]++, total++;
	for (int a = 0, acc = 0; a < 256; a++)
		if ((acc += hist[a]) >= total * 8 / 10)
		{
			L = a;
			break;
		}
	for (int y = y0; y <= y1; y += 2)
		for (int x = x0; x <= x1; x += 2)
			if (IN_BAND(x, y) && abs(pix_lum(SRC(x, y)) - L) <= 10)
			{
				const unsigned char *q = SRC(x, y);
				paper[0] += q[0], paper[1] += q[1], paper[2] += q[2], pn++;
			}
	if (!pn)
		return NULL;
	for (int c = 0; c < 3; c++)
		pc[c] = (unsigned char)(paper[c] / pn);

	P = fz_clampi((int)(fz_min(cx1 - cx0, cy1 - cy0) / 10), 12, 48) & ~1;
	G = P / 2;
	Ps = fz_maxi(4, (int)(P * ratio));
	fz_var(cand);
	fz_var(assign);
	fz_var(out);
	fz_var(jpeg);
	fz_var(img);
	fz_try(ctx)
	{
		int bw = fz_maxi(2 * Ps, fz_mini(cw, ch) * 15 / 100), step = fz_maxi(2, Ps / 2), sample = fz_maxi(1, Ps / 12);
		cand = fz_malloc(ctx, 512 * sizeof(*cand));
		/* Blank patches near the edges. */
		for (int y = y0; y + Ps <= y1 && n < 512; y += step)
			for (int x = x0; x + Ps <= x1 && n < 512; x += step)
			{
				int lo = 255, hi = 0;
				long sum = 0, cnt = 0;
				if (!(x - x0 < bw || x1 - (x + Ps) < bw || y - y0 < bw || y1 - (y + Ps) < bw))
					continue;
				for (int yy = y; yy < y + Ps; yy += sample)
					for (int xx = x; xx < x + Ps; xx += sample)
					{
						int l = pix_lum(SRC(xx, yy));
						lo = fz_mini(lo, l), hi = fz_maxi(hi, l), sum += l, cnt++;
					}
				if (hi - lo <= 45 && abs((int)(sum / cnt) - L) <= 18)
					cand[n][0] = x, cand[n][1] = y, n++;
			}
		if (n >= 3)
		{
			gw = ow / G + 3, gh = oh / G + 3;
			assign = fz_malloc(ctx, (size_t)gw * gh * sizeof(int));
			for (int i = 0; i < gw * gh; i++)
				assign[i] = (int)((seed = seed * 1103515245u + 12345u) >> 8) % n;
			out = fz_new_pixmap(ctx, fz_device_rgb(ctx), ow, oh, NULL, 0);
			for (int y = 0; y < oh; y++)
			{
				unsigned char *row = out->samples + (size_t)y * out->stride;
				for (int x = 0; x < ow; x++)
				{
					unsigned char *o = row + x * 3;
					float dx = fz_max(fz_max(cx0 - x, x + 1 - cx1), 0), dy = fz_max(fz_max(cy0 - y, y + 1 - cy1), 0), d = fz_max(dx, dy);
					float acc[3] = { 0, 0, 0 }, wsum = 0, t;
					if (d <= 0)
					{
						memcpy(o, pc, 3);
						continue;
					}
					for (int b = y / G - 1; b <= y / G; b++)
						for (int a = x / G - 1; a <= x / G; a++)
						{
							int lx = x - a * G, ly = y - b * G, idx = assign[(b + 1) * gw + (a + 1)];
							float wx = 1 - fabsf(lx - (P - 1) / 2.0f) / (P / 2.0f), wy = 1 - fabsf(ly - (P - 1) / 2.0f) / (P / 2.0f), w = fz_max(wx, 0.01f) * fz_max(wy, 0.01f);
							const unsigned char *q = SRC(cand[idx][0] + (int)(lx * ratio), cand[idx][1] + (int)(ly * ratio));
							acc[0] += w * q[0], acc[1] += w * q[1], acc[2] += w * q[2], wsum += w;
						}
					t = d / P;
					if (t < 1)
					{
						/* Near the content: the softened edge beside it, fading into the paper. */
						int ex = (int)fz_clamp(x, cx0, cx1 - 1), ey = (int)fz_clamp(y, cy0, cy1 - 1), r = fz_maxi(2, (int)(2 * ratio)), st = fz_maxi(1, r / 2);
						int sx = x0 + (int)((ex - cx0) * ratio), sy = y0 + (int)((ey - cy0) * ratio);
						float e[3] = { 0, 0, 0 }, en = 0, sm = t * t * (3 - 2 * t);
						for (int yy = sy - r; yy <= sy + r; yy += st)
							for (int xx = sx - r; xx <= sx + r; xx += st)
							{
								const unsigned char *q = SRC(fz_clampi(xx, x0, x1), fz_clampi(yy, y0, y1));
								e[0] += q[0], e[1] += q[1], e[2] += q[2], en++;
							}
						for (int c = 0; c < 3; c++)
							o[c] = (unsigned char)fz_clamp(e[c] / en * (1 - sm) + acc[c] / wsum * sm, 0, 255);
					}
					else
						for (int c = 0; c < 3; c++)
							o[c] = (unsigned char)fz_clamp(acc[c] / wsum, 0, 255);
				}
			}
			/* As a JPEG: paper grain doesn't compress losslessly. */
			jpeg = fz_new_buffer_from_pixmap_as_jpeg(ctx, out, fz_default_color_params, 88, 0);
			img = fz_new_image_from_buffer(ctx, jpeg);
			ref = pdf_add_image(ctx, doc, img);
		}
	}
	fz_always(ctx)
	{
		fz_free(ctx, cand);
		fz_free(ctx, assign);
		fz_drop_pixmap(ctx, out);
		fz_drop_buffer(ctx, jpeg);
		fz_drop_image(ctx, img);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
	#undef SRC
	#undef IN_BAND
	return ref;
}

/* Defined with the stamps below: keep stamps out of a content rewrite. */
static pdf_obj *stamps_aside(fz_context *ctx, pdf_page *page);
static void stamps_back(fz_context *ctx, pdf_page *page, pdf_obj *saved);

int fo_pdf_page_size(fo_ctx *c, fo_page *p, const float crop[4], const float size[2], int fit, float ax, float ay, int remove, int fill, const float rgb[3])
{
	pdf_page *page = pdf_page_from_fz_page(CTX, (fz_page *)p);
	pdf_document *doc = page ? page->doc : NULL;
	fz_buffer *old = NULL, *buf = NULL;
	fz_pixmap *pix = NULL;
	pdf_obj *res = NULL, *xobjs = NULL, *form = NULL, *contents = NULL, *img = NULL;
	if (!page)
	{
		snprintf(c->err, sizeof c->err, "not a PDF page");
		return -1;
	}
	fz_var(old);
	fz_var(buf);
	fz_var(pix);
	fz_var(res);
	fz_var(form);
	fz_var(contents);
	fz_var(img);
	fz_try(CTX)
	{
		pdf_obj *pobj = page->obj;
		fz_rect media, bounds, C;
		fz_matrix ctm, inv;
		pdf_page_transform(CTX, page, &media, &ctm);
		bounds = fz_transform_rect(media, ctm);
		C = fz_intersect_rect(fz_make_rect(crop[0] + bounds.x0, crop[1] + bounds.y0, crop[2] + bounds.x0, crop[3] + bounds.y0), bounds);
		if (C.x1 - C.x0 < 1 || C.y1 - C.y0 < 1)
			fz_throw(CTX, FZ_ERROR_ARGUMENT, "the crop box is empty");
		inv = fz_invert_matrix(ctm);

		/* Content outside: deleted (redacted without boxes), and comments fully outside dropped. */
		if (remove)
		{
			fz_rect strips[4] = {
				{ bounds.x0, bounds.y0, C.x0, bounds.y1 }, { C.x1, bounds.y0, bounds.x1, bounds.y1 },
				{ C.x0, bounds.y0, C.x1, C.y0 }, { C.x0, C.y1, C.x1, bounds.y1 },
			};
			pdf_redact_options opts = { 0, PDF_REDACT_IMAGE_PIXELS, PDF_REDACT_LINE_ART_REMOVE_IF_COVERED, PDF_REDACT_TEXT_REMOVE };
			pdf_annot *a, *next;
			pdf_obj *annots = pdf_dict_get(CTX, pobj, PDF_NAME(Annots));
			int any = 0;
			/* pdf_redact_page applies every redaction mark on the page: marks
			 * someone placed and hasn't applied yet are hidden from it meanwhile. */
			for (int i = 0; i < pdf_array_len(CTX, annots); i++)
			{
				pdf_obj *o = pdf_array_get(CTX, annots, i);
				if (pdf_name_eq(CTX, pdf_dict_get(CTX, o, PDF_NAME(Subtype)), PDF_NAME(Redact)))
					pdf_dict_puts_drop(CTX, o, "Subtype", pdf_new_name(CTX, "PaginautKeepRedact"));
			}
			for (a = pdf_first_annot(CTX, page); a; a = next)
			{
				next = pdf_next_annot(CTX, a);
				if (fz_is_empty_rect(fz_intersect_rect(pdf_bound_annot(CTX, a), C)))
					pdf_delete_annot(CTX, page, a);
			}
			for (int i = 0; i < 4; i++)
				if (strips[i].x1 - strips[i].x0 > 0.01f && strips[i].y1 - strips[i].y0 > 0.01f)
				{
					pdf_annot *r = pdf_create_annot(CTX, page, PDF_ANNOT_REDACT);
					pdf_set_annot_rect(CTX, r, strips[i]);
					pdf_drop_annot(CTX, r);
					any = 1;
				}
			if (any)
			{
				pdf_obj *saved = stamps_aside(CTX, page);
				fz_try(CTX)
				{
					pdf_redact_page(CTX, doc, page, &opts);
					stamps_back(CTX, page, saved);
				}
				fz_always(CTX)
					pdf_drop_obj(CTX, saved);
				fz_catch(CTX)
					fz_rethrow(CTX);
			}
			annots = pdf_dict_get(CTX, pobj, PDF_NAME(Annots));
			for (int i = 0; i < pdf_array_len(CTX, annots); i++)
			{
				pdf_obj *o = pdf_array_get(CTX, annots, i);
				if (!strcmp(pdf_to_name(CTX, pdf_dict_get(CTX, o, PDF_NAME(Subtype))), "PaginautKeepRedact"))
					pdf_dict_put(CTX, o, PDF_NAME(Subtype), PDF_NAME(Redact));
			}
		}

		pdf_dict_del(CTX, pobj, PDF_NAME(TrimBox));
		pdf_dict_del(CTX, pobj, PDF_NAME(BleedBox));
		pdf_dict_del(CTX, pobj, PDF_NAME(ArtBox));
		if (!(size && size[0] > 0 && size[1] > 0))
		{
			/* Crop only: the page box shrinks, nothing moves. */
			fz_rect cu = fz_transform_rect(C, inv);
			pdf_dict_put_rect(CTX, pobj, PDF_NAME(CropBox), cu);
			if (remove)
				pdf_dict_put_rect(CTX, pobj, PDF_NAME(MediaBox), cu);
		}
		else
		{
			/* Resize: the content (from the crop box) is placed on a W×H page. */
			float W = size[0], H = size[1];
			float cw = C.x1 - C.x0, ch = C.y1 - C.y0;
			float s = fit == 0 ? fz_min(W / cw, H / ch) : fit == 1 ? fz_max(W / cw, H / ch) : 1;
			float pw = cw * s, ph = ch * s, ox = (W - pw) * ax, oy = (H - ph) * ay;
			fz_matrix flip = { 1, 0, 0, -1, 0, H };
			fz_matrix place = fz_concat(fz_concat(fz_translate(-C.x0, -C.y0), fz_scale(s, s)), fz_translate(ox, oy));
			fz_matrix T = fz_concat(fz_concat(ctm, place), flip);
			fz_rect page_box = fz_make_rect(0, 0, W, H);
			fz_rect placed = fz_intersect_rect(fz_transform_rect(fz_make_rect(ox, oy, ox + pw, oy + ph), flip), page_box);
			pdf_obj *group = pdf_dict_get(CTX, pobj, PDF_NAME(Group));
			pdf_annot *a;

			old = fz_new_buffer(CTX, 1024);
			append_contents(CTX, old, pdf_dict_get(CTX, pobj, PDF_NAME(Contents)));
			form = pdf_new_xobject(CTX, doc, media, fz_identity, pdf_dict_get_inheritable(CTX, pobj, PDF_NAME(Resources)), old);
			if (group)
				pdf_dict_put(CTX, form, PDF_NAME(Group), group);
			res = pdf_new_dict(CTX, doc, 2);
			xobjs = pdf_dict_put_dict(CTX, res, PDF_NAME(XObject), 6);
			pdf_dict_puts(CTX, xobjs, "PaginautPage", form);
			buf = fz_new_buffer(CTX, 512);

			/* The new space around the content. */
			if (fill && (placed.x0 > 0.01f || placed.y0 > 0.01f || placed.x1 < W - 0.01f || placed.y1 < H - 0.01f))
			{
				fz_rect top = { placed.x0, placed.y1, placed.x1, H }, bottom = { placed.x0, 0, placed.x1, placed.y0 };
				fz_rect left = { 0, placed.y0, placed.x0, placed.y1 }, right = { placed.x1, placed.y0, W, placed.y1 };
				fz_rect corners[4] = { { 0, placed.y1, placed.x0, H }, { placed.x1, placed.y1, W, H }, { 0, 0, placed.x0, placed.y0 }, { placed.x1, 0, W, placed.y0 } };
				fz_append_string(CTX, buf, "q\n");
				if (fill == 1)
				{
					unsigned char col[3] = { (unsigned char)(rgb[0] * 255 + 0.5f), (unsigned char)(rgb[1] * 255 + 0.5f), (unsigned char)(rgb[2] * 255 + 0.5f) };
					put_color_rect(CTX, buf, col, top);
					put_color_rect(CTX, buf, col, bottom);
					put_color_rect(CTX, buf, col, left);
					put_color_rect(CTX, buf, col, right);
					for (int i = 0; i < 4; i++)
						put_color_rect(CTX, buf, col, corners[i]);
				}
				else
				{
					/* The content as pixels, for the paper (fill 3) or its edges stretched outwards (fill 2, and
					 * the paper's fallback). */
					float k = fz_min(2.0f, 1400.0f / fz_max(cw, ch));
					int x0, y0, x1, y1;
					struct { fz_rect r; const char *name; int sx, sy, w, h; } strips[4];
					const unsigned char *tl, *tr, *bl, *br;
					pix = fz_new_pixmap_from_page(CTX, (fz_page *)p, fz_concat(fz_translate(-bounds.x0, -bounds.y0), fz_scale(k, k)), fz_device_rgb(CTX), 0);
					x0 = fz_clampi((int)((C.x0 - bounds.x0) * k), 0, pix->w - 1);
					y0 = fz_clampi((int)((C.y0 - bounds.y0) * k), 0, pix->h - 1);
					x1 = fz_clampi((int)((C.x1 - bounds.x0) * k) - 1, x0, pix->w - 1);
					y1 = fz_clampi((int)((C.y1 - bounds.y0) * k) - 1, y0, pix->h - 1);
					if (fill == 3 && (img = paper_texture(CTX, doc, pix, x0, y0, x1, y1, k, s, W, H, placed)) != NULL)
					{
						pdf_dict_puts(CTX, xobjs, "PaginautPaper", img);
						pdf_drop_obj(CTX, img);
						img = NULL;
						/* The whole page drawn, but only the margins seen (the content's place cut out). */
						fz_append_printf(CTX, buf, "q 0 0 %g %g re %g %g %g %g re W* n %g 0 0 %g 0 0 cm /PaginautPaper Do Q\n",
							W, H, placed.x0, placed.y0, placed.x1 - placed.x0, placed.y1 - placed.y0, W, H);
					}
					else
					{
						strips[0].r = top; strips[0].name = "PaginautT"; strips[0].sx = x0; strips[0].sy = y0; strips[0].w = x1 - x0 + 1; strips[0].h = 1;
						strips[1].r = bottom; strips[1].name = "PaginautB"; strips[1].sx = x0; strips[1].sy = y1; strips[1].w = x1 - x0 + 1; strips[1].h = 1;
						strips[2].r = left; strips[2].name = "PaginautL"; strips[2].sx = x0; strips[2].sy = y0; strips[2].w = 1; strips[2].h = y1 - y0 + 1;
						strips[3].r = right; strips[3].name = "PaginautR"; strips[3].sx = x1; strips[3].sy = y0; strips[3].w = 1; strips[3].h = y1 - y0 + 1;
						for (int i = 0; i < 4; i++)
						{
							fz_rect r = strips[i].r;
							if (r.x1 - r.x0 < 0.01f || r.y1 - r.y0 < 0.01f)
								continue;
							img = strip_image(CTX, doc, pix, strips[i].sx, strips[i].sy, strips[i].w, strips[i].h);
							pdf_dict_puts(CTX, xobjs, strips[i].name, img);
							pdf_drop_obj(CTX, img);
							img = NULL;
							fz_append_printf(CTX, buf, "q %g 0 0 %g %g %g cm /%s Do Q\n", r.x1 - r.x0, r.y1 - r.y0, r.x0, r.y0, strips[i].name);
						}
						tl = pix->samples + y0 * pix->stride + x0 * pix->n;
						tr = pix->samples + y0 * pix->stride + x1 * pix->n;
						bl = pix->samples + y1 * pix->stride + x0 * pix->n;
						br = pix->samples + y1 * pix->stride + x1 * pix->n;
						put_color_rect(CTX, buf, tl, corners[0]);
						put_color_rect(CTX, buf, tr, corners[1]);
						put_color_rect(CTX, buf, bl, corners[2]);
						put_color_rect(CTX, buf, br, corners[3]);
					}
				}
				fz_append_string(CTX, buf, "Q\n");
			}
			/* The content, clipped to where the crop box went. */
			fz_append_printf(CTX, buf, "q %g %g %g %g re W n %g %g %g %g %g %g cm /PaginautPage Do Q\n",
				placed.x0, placed.y0, placed.x1 - placed.x0, placed.y1 - placed.y0, T.a, T.b, T.c, T.d, T.e, T.f);
			contents = pdf_add_stream(CTX, doc, buf, NULL, 0);

			/* Comments, links and form fields move with the content. */
			{
				pdf_obj *annots = pdf_dict_get(CTX, pobj, PDF_NAME(Annots));
				for (int i = 0; i < pdf_array_len(CTX, annots); i++)
					transform_annot_obj(CTX, pdf_array_get(CTX, annots, i), T);
			}
			pdf_dict_put_rect(CTX, pobj, PDF_NAME(MediaBox), page_box);
			pdf_dict_del(CTX, pobj, PDF_NAME(CropBox));
			pdf_dict_put_int(CTX, pobj, PDF_NAME(Rotate), 0);
			pdf_dict_put(CTX, pobj, PDF_NAME(Resources), res);
			pdf_dict_put(CTX, pobj, PDF_NAME(Contents), contents);
			for (a = pdf_first_annot(CTX, page); a; a = pdf_next_annot(CTX, a))
				redraw_moved(CTX, a);
			for (a = pdf_first_widget(CTX, page); a; a = pdf_next_widget(CTX, a))
				redraw_moved(CTX, a);
		}
	}
	fz_always(CTX)
	{
		fz_drop_buffer(CTX, old);
		fz_drop_buffer(CTX, buf);
		fz_drop_pixmap(CTX, pix);
		pdf_drop_obj(CTX, res);
		pdf_drop_obj(CTX, form);
		pdf_drop_obj(CTX, contents);
		pdf_drop_obj(CTX, img);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}


static pdf_obj *page_own_resources(fz_context *ctx, pdf_document *doc, pdf_obj *pobj);

/* Rewriting a page's content (redaction, picture edits) merges its streams into one and
 * keeps only the resources that content uses; stamps (page numbers, watermarks) keep their
 * own flagged streams so they can be removed again. These set them aside, with the form
 * objects and layer they draw with, and put them back: those before the page's own content
 * in front, the rest after it. */
static pdf_obj *stamps_aside(fz_context *ctx, pdf_page *page)
{
	pdf_document *doc = page->doc;
	pdf_obj *contents = pdf_dict_get(ctx, page->obj, PDF_NAME(Contents));
	pdf_obj *front = NULL, *back = NULL, *rest = NULL, *saved = NULL;
	int seen_own = 0;
	if (!pdf_is_array(ctx, contents))
		return NULL;
	fz_var(front);
	fz_var(back);
	fz_var(rest);
	fz_try(ctx)
	{
		front = pdf_new_array(ctx, doc, 2);
		back = pdf_new_array(ctx, doc, 2);
		rest = pdf_new_array(ctx, doc, 4);
		for (int i = 0; i < pdf_array_len(ctx, contents); i++)
		{
			pdf_obj *s = pdf_array_get(ctx, contents, i);
			/* Recognised text (an OCR layer) is found by the mark on its own streams. The rewrite that follows
			 * writes the page's content as one stream, the layer's text in it and the mark gone (the layer
			 * can't be set aside like a stamp: a redaction has to take its words out too). The page is marked
			 * instead, so it still counts as having a layer, and the layer can still be removed. */
			if (pdf_to_bool(ctx, pdf_dict_gets(ctx, s, "PaginautOCR")))
				pdf_dict_puts(ctx, page->obj, "PaginautOCRMerged", PDF_TRUE);
			if (pdf_dict_gets(ctx, s, "PaginautStamp"))
				pdf_array_push(ctx, seen_own ? back : front, s);
			else
			{
				pdf_array_push(ctx, rest, s);
				seen_own = 1;
			}
		}
		if (pdf_array_len(ctx, front) || pdf_array_len(ctx, back))
		{
			pdf_obj *res = pdf_dict_get_inheritable(ctx, page->obj, PDF_NAME(Resources));
			pdf_obj *xobjs = pdf_dict_get(ctx, res, PDF_NAME(XObject)), *keep;
			saved = pdf_new_array(ctx, doc, 3);
			pdf_array_push(ctx, saved, front);
			pdf_array_push(ctx, saved, back);
			keep = pdf_array_push_dict(ctx, saved, 4);
			for (int i = 0; i < pdf_dict_len(ctx, xobjs); i++)
				if (!strncmp(pdf_to_name(ctx, pdf_dict_get_key(ctx, xobjs, i)), "PgnStamp", 8))
					pdf_dict_put(ctx, keep, pdf_dict_get_key(ctx, xobjs, i), pdf_dict_get_val(ctx, xobjs, i));
			if (pdf_dict_getp(ctx, res, "Properties/PgnWM"))
				pdf_dict_puts(ctx, keep, "PgnWM", pdf_dict_getp(ctx, res, "Properties/PgnWM"));
			pdf_dict_put(ctx, page->obj, PDF_NAME(Contents), rest);
		}
	}
	fz_always(ctx)
	{
		pdf_drop_obj(ctx, front);
		pdf_drop_obj(ctx, back);
		pdf_drop_obj(ctx, rest);
	}
	fz_catch(ctx)
	{
		pdf_drop_obj(ctx, saved);
		fz_rethrow(ctx);
	}
	return saved;
}

static void stamps_back(fz_context *ctx, pdf_page *page, pdf_obj *saved)
{
	pdf_obj *arr = NULL, *contents;
	/* A filter's output closes every q it opens, so what's drawn after it can't be moved by
	 * it: marked like the q … Q wrap, so later additions don't wrap (and nest) again. */
	contents = pdf_dict_get(ctx, page->obj, PDF_NAME(Contents));
	if (pdf_is_stream(ctx, contents))
		pdf_dict_puts(ctx, contents, "PaginautWrap", PDF_TRUE);
	if (!saved)
		return;
	fz_var(arr);
	fz_try(ctx)
	{
		pdf_obj *front = pdf_array_get(ctx, saved, 0), *back = pdf_array_get(ctx, saved, 1);
		contents = pdf_dict_get(ctx, page->obj, PDF_NAME(Contents));
		arr = pdf_new_array(ctx, page->doc, 4);
		for (int i = 0; i < pdf_array_len(ctx, front); i++)
			pdf_array_push(ctx, arr, pdf_array_get(ctx, front, i));
		if (pdf_is_array(ctx, contents))
			for (int i = 0; i < pdf_array_len(ctx, contents); i++)
				pdf_array_push(ctx, arr, pdf_array_get(ctx, contents, i));
		else if (contents)
			pdf_array_push(ctx, arr, contents);
		for (int i = 0; i < pdf_array_len(ctx, back); i++)
			pdf_array_push(ctx, arr, pdf_array_get(ctx, back, i));
		pdf_dict_put(ctx, page->obj, PDF_NAME(Contents), arr);
		{
			pdf_obj *keep = pdf_array_get(ctx, saved, 2), *res = page_own_resources(ctx, page->doc, page->obj), *xobjs, *props;
			for (int i = 0; i < pdf_dict_len(ctx, keep); i++)
			{
				pdf_obj *key = pdf_dict_get_key(ctx, keep, i);
				if (!strcmp(pdf_to_name(ctx, key), "PgnWM"))
				{
					props = pdf_dict_get(ctx, res, PDF_NAME(Properties));
					if (!props)
						props = pdf_dict_put_dict(ctx, res, PDF_NAME(Properties), 1);
					pdf_dict_put(ctx, props, key, pdf_dict_get_val(ctx, keep, i));
					continue;
				}
				xobjs = pdf_dict_get(ctx, res, PDF_NAME(XObject));
				if (!xobjs)
					xobjs = pdf_dict_put_dict(ctx, res, PDF_NAME(XObject), 1);
				pdf_dict_put(ctx, xobjs, key, pdf_dict_get_val(ctx, keep, i));
			}
		}
	}
	fz_always(ctx)
		pdf_drop_obj(ctx, arr);
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* ---------------------------------------------------------------- stamps (page numbers, headers, watermarks) */

struct fo_stamp
{
	pdf_page *page;
	float w, h;
	fz_device *dev;
	pdf_obj *res;
	fz_buffer *contents;
};

static const char *stamp_subtype(const char *kind)
{
	return !strcmp(kind, "Watermark") ? "Watermark" : !strcmp(kind, "Background") ? "Background" : "Header";
}

fo_stamp *fo_stamp_begin(fo_ctx *c, fo_page *p)
{
	pdf_page *page = pdf_page_from_fz_page(CTX, (fz_page *)p);
	fo_stamp *st = NULL;
	if (!page)
	{
		snprintf(c->err, sizeof c->err, "not a PDF page");
		return NULL;
	}
	fz_var(st);
	fz_try(CTX)
	{
		fz_rect b = fz_bound_page(CTX, (fz_page *)p);
		st = fz_malloc_struct(CTX, fo_stamp);
		st->page = page;
		st->w = b.x1 - b.x0;
		st->h = b.y1 - b.y0;
		st->dev = pdf_page_write(CTX, page->doc, fz_make_rect(0, 0, st->w, st->h), &st->res, &st->contents);
	}
	fz_catch(CTX)
	{
		fz_free(CTX, st);
		FAIL();
		return NULL;
	}
	return (fo_stamp *)st;
}

void fo_stamp_drop(fo_ctx *c, fo_stamp *st)
{
	if (!st)
		return;
	fz_try(CTX)
		fz_close_device(CTX, st->dev);
	fz_catch(CTX)
		;
	fz_drop_device(CTX, st->dev);
	pdf_drop_obj(CTX, st->res);
	fz_drop_buffer(CTX, st->contents);
	fz_free(CTX, st);
}

/* A story laid out edge to edge: MuPDF's own style sheet gives the body a 1em margin. */
static fz_story *new_story(fz_context *ctx, fz_buffer *html, const char *css, fz_archive *arch)
{
	fz_story *story = NULL;
	char *full = fz_malloc(ctx, strlen(css) + 32);
	fz_try(ctx)
	{
		strcpy(full, "body{margin:0;padding:0}");
		strcat(full, css);
		story = fz_new_story(ctx, html, full, 12, arch);
	}
	fz_always(ctx)
		fz_free(ctx, full);
	fz_catch(ctx)
		fz_rethrow(ctx);
	return story;
}

static fz_matrix to_matrix(const float m[6])
{
	return fz_make_matrix(m[0], m[1], m[2], m[3], m[4], m[5]);
}

/* ---------------------------------------------------------------- shaped text

 * Text the HTML engine shapes (Indic conjuncts and reordered vowel signs, Arabic joining forms) has glyphs that
 * stand for several letters, or for none in particular. A PDF font's ToUnicode maps single glyphs, so such text
 * copied and searched as blanks or in the wrong order. Runs of it are drawn inside ActualText holding their
 * letters (in reading order: the HTML engine lists a cluster's letters after its first glyph); plain letters
 * and spaces are left as they are, so words stay searchable one by one. MuPDF's PDF writer device is patched
 * to write it (native/build-mupdf.ps1). */

/* A letter from a script that is shaped: its glyph may be a joined or positional form. */
static int shaped_letter(int ucs)
{
	return ucs >= 0x0590;
}

/* Where the cluster starting at item i ends: an item and those after it that are extra letters (no glyph) or
 * extra glyphs (no letter). */
static int cluster_end(const fz_text_span *span, int i)
{
	int j = i + 1;
	while (j < span->len && (span->items[j].gid < 0 || span->items[j].ucs < 0))
		j++;
	return j;
}

static int cluster_shaped(const fz_text_span *span, int i, int end)
{
	return end - i > 1 || span->items[i].gid < 0 || shaped_letter(span->items[i].ucs);
}

/* Items [a, b) of a span as text of their own, inside ActualText when shaped. */
static void shaped_run(fz_context *ctx, fz_device *target, const fz_text_span *span, int a, int b, int shaped,
	fz_matrix ctm, fz_colorspace *cs, const float *color, float alpha, fz_color_params cp)
{
	fz_text *t = NULL;
	char *letters = NULL;
	int *order = NULL;
	int began = 0, m = b - a;
	fz_var(t);
	fz_var(letters);
	fz_var(order);
	fz_var(began);
	fz_try(ctx)
	{
		size_t n = 0;
		t = fz_new_text(ctx);
		order = fz_malloc(ctx, (size_t)m * sizeof(int));
		for (int k = 0; k < m; k++)
			order[k] = a + k;
		if (shaped)
		{
			letters = fz_malloc(ctx, (size_t)m * FZ_UTFMAX + 1);
			for (int i = a; i < b; i++)
				if (span->items[i].ucs > 0)
					n += fz_runetochar(letters + n, span->items[i].ucs);
			letters[n] = 0;
			/* The letters are listed in reading order, so a vowel sign drawn before its letter (the i of कि)
			 * comes after it: drawn so, reading the text back jumps backwards and starts a new word.
			 * Left-to-right text is drawn left to right (a stable sort); the ActualText keeps the reading order. */
			if (!(span->bidi_level & 1))
				for (int k = 1; k < m; k++)
				{
					int v = order[k], j = k;
					for (; j > 0 && span->items[order[j - 1]].x > span->items[v].x; j--)
						order[j] = order[j - 1];
					order[j] = v;
				}
		}
		for (int k = 0; k < m; k++)
		{
			const fz_text_item *it = &span->items[order[k]];
			fz_matrix trm = span->trm;
			trm.e = it->x;
			trm.f = it->y;
			fz_show_glyph_aux(ctx, t, span->font, trm, it->adv, it->gid, it->ucs, it->cid, span->wmode, span->bidi_level,
				(fz_bidi_direction)span->markup_dir, (fz_text_language)span->language);
		}
		if (letters)
		{
			fz_begin_metatext(ctx, target, FZ_METATEXT_ACTUALTEXT, letters);
			began = 1;
		}
		fz_fill_text(ctx, target, t, ctm, cs, color, alpha, cp);
		if (began)
		{
			began = 0;
			fz_end_metatext(ctx, target);
		}
	}
	fz_always(ctx)
	{
		if (began)
			fz_end_metatext(ctx, target);
		fz_drop_text(ctx, t);
		fz_free(ctx, letters);
		fz_free(ctx, order);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* The device stamp text is drawn through: how opaque the text is goes with each piece of it. (A group with an alpha
 * isn't enough: MuPDF's PDF writer leaves the group's alpha out, and the text came out solid.) */
typedef struct
{
	fz_device super;
	float opacity;
} st_device;

static void st_fill_text(fz_context *ctx, fz_device *dev, const fz_text *text, fz_matrix ctm, fz_colorspace *cs, const float *color, float alpha, fz_color_params cp)
{
	fz_device *target = dev->passthrough;
	int any = 0;
	alpha *= ((st_device *)dev)->opacity;
	for (const fz_text_span *span = text->head; span && !any; span = span->next)
		for (int i = 0; i < span->len && !any; i = cluster_end(span, i))
			any = cluster_shaped(span, i, cluster_end(span, i));
	if (!any)
	{
		fz_fill_text(ctx, target, text, ctm, cs, color, alpha, cp);
		return;
	}
	for (const fz_text_span *span = text->head; span; span = span->next)
	{
		int i = 0;
		while (i < span->len)
		{
			int shaped = cluster_shaped(span, i, cluster_end(span, i)), k = cluster_end(span, i);
			/* The run goes on while the clusters are of the same kind. */
			while (k < span->len && cluster_shaped(span, k, cluster_end(span, k)) == shaped)
				k = cluster_end(span, k);
			shaped_run(ctx, target, span, i, k, shaped, ctm, cs, color, alpha, cp);
			i = k;
		}
	}
}

/* Lays out a story onto dev with shaped text marked (see above), `opacity` opaque. dev stays open. `whole`: a word
 * wider than the story's box is drawn past its edge (MuPDF clips the story to its box, which hid the rest of it). */
static void draw_story_text(fz_context *ctx, fz_story *story, fz_device *dev, fz_matrix ctm, float opacity, int whole)
{
	fz_device *sd = fz_new_passthrough_device_of_size(ctx, dev, sizeof(st_device));
	((st_device *)sd)->opacity = opacity;
	sd->fill_text = st_fill_text;
	if (whole)
	{
		/* (The box's is the only clip there is: text alone sets none.) */
		sd->clip_path = NULL;
		sd->pop_clip = NULL;
	}
	fz_try(ctx)
	{
		fz_draw_story(ctx, story, sd, ctm);
		/* Closing a passthrough device closes its target too: not this one. */
		sd->close_device = NULL;
		fz_close_device(ctx, sd);
	}
	fz_always(ctx)
		fz_drop_device(ctx, sd);
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* Text laid out by MuPDF's HTML engine (shaping, Indic scripts, fallback fonts)
 * in a box `width` wide. valign: the box's top (0), middle (1) or bottom (2)
 * sits at y = 0 of the box space; m takes box space to page coordinates. */
int fo_stamp_text(fo_ctx *c, fo_stamp *st, const char *html, const char *css, float width, int valign, const float m[6], float opacity)
{
	fz_buffer *buf = NULL;
	fz_story *story = NULL;
	fz_var(buf);
	fz_var(story);
	fz_try(CTX)
	{
		fz_rect filled;
		float hgt;
		fz_matrix ctm;
		buf = fz_new_buffer_from_copied_data(CTX, (const unsigned char *)html, strlen(html));
		story = new_story(CTX, buf, css, NULL);
		fz_place_story(CTX, story, fz_make_rect(0, 0, width, 100000), &filled);
		hgt = filled.y1 - filled.y0;
		ctm = fz_concat(fz_translate(0, -hgt * valign / 2.0f), to_matrix(m));
		draw_story_text(CTX, story, st->dev, ctm, opacity, 0);
	}
	fz_always(CTX)
	{
		fz_drop_story(CTX, story);
		fz_drop_buffer(CTX, buf);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}

/* A picture filling the w×h box at the box origin; m takes box space to page coordinates. */
int fo_stamp_image(fo_ctx *c, fo_stamp *st, const unsigned char *data, size_t len, float w, float h, const float m[6], float opacity)
{
	fz_buffer *buf = NULL;
	fz_image *img = NULL;
	fz_var(buf);
	fz_var(img);
	fz_try(CTX)
	{
		buf = fz_new_buffer_from_copied_data(CTX, data, len);
		img = fz_new_image_from_buffer(CTX, buf);
		fz_fill_image(CTX, st->dev, img, fz_concat(fz_scale(w, h), to_matrix(m)), opacity, fz_default_color_params);
	}
	fz_always(CTX)
	{
		fz_drop_image(CTX, img);
		fz_drop_buffer(CTX, buf);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}

static pdf_obj *page_own_resources(fz_context *ctx, pdf_document *doc, pdf_obj *pobj)
{
	pdf_obj *res = pdf_dict_get(ctx, pobj, PDF_NAME(Resources));
	if (!res)
	{
		pdf_obj *inherited = pdf_dict_get_inheritable(ctx, pobj, PDF_NAME(Resources));
		res = inherited ? pdf_copy_dict(ctx, inherited) : pdf_new_dict(ctx, doc, 1);
		pdf_dict_put_drop(ctx, pobj, PDF_NAME(Resources), res);
	}
	return res;
}

/* The document's "Watermark" layer (optional content), made on first use. */
static pdf_obj *watermark_layer(fz_context *ctx, pdf_document *doc)
{
	pdf_obj *root = pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Root));
	pdf_obj *ocp = pdf_dict_get(ctx, root, PDF_NAME(OCProperties));
	pdf_obj *ocgs, *d, *order, *ocg, *usage;
	if (!ocp)
		ocp = pdf_dict_put_dict(ctx, root, PDF_NAME(OCProperties), 2);
	ocgs = pdf_dict_get(ctx, ocp, PDF_NAME(OCGs));
	if (!ocgs)
		ocgs = pdf_dict_put_array(ctx, ocp, PDF_NAME(OCGs), 1);
	for (int i = 0; i < pdf_array_len(ctx, ocgs); i++)
		if (pdf_dict_gets(ctx, pdf_array_get(ctx, ocgs, i), "PaginautLayer"))
			return pdf_array_get(ctx, ocgs, i);
	ocg = pdf_add_new_dict(ctx, doc, 4);
	pdf_dict_put(ctx, ocg, PDF_NAME(Type), PDF_NAME(OCG));
	pdf_dict_put_text_string(ctx, ocg, PDF_NAME(Name), "Watermark");
	pdf_dict_puts_drop(ctx, ocg, "PaginautLayer", PDF_TRUE);
	usage = pdf_dict_put_dict(ctx, ocg, PDF_NAME(Usage), 1);
	{
		pdf_obj *el = pdf_new_dict(ctx, doc, 1);
		pdf_dict_put_name(ctx, el, PDF_NAME(Subtype), "WM");
		pdf_dict_puts_drop(ctx, usage, "PageElement", el);
	}
	pdf_array_push(ctx, ocgs, ocg);
	d = pdf_dict_get(ctx, ocp, PDF_NAME(D));
	if (!d)
		d = pdf_dict_put_dict(ctx, ocp, PDF_NAME(D), 2);
	order = pdf_dict_get(ctx, d, PDF_NAME(Order));
	if (!order)
		order = pdf_dict_put_array(ctx, d, PDF_NAME(Order), 1);
	pdf_array_push(ctx, order, ocg);
	pdf_drop_obj(ctx, ocg);
	return ocg;
}

static pdf_obj *add_stamp_stream(fz_context *ctx, pdf_document *doc, const char *kind, fz_buffer *b)
{
	pdf_obj *d = pdf_new_dict(ctx, doc, 2), *ref = NULL;
	fz_try(ctx)
	{
		pdf_dict_puts_drop(ctx, d, "PaginautStamp", pdf_new_name(ctx, kind));
		ref = pdf_add_stream(ctx, doc, b, d, 0);
	}
	fz_always(ctx)
		pdf_drop_obj(ctx, d);
	fz_catch(ctx)
		fz_rethrow(ctx);
	return ref;
}

/* Puts what was drawn on the page, behind or in front of its content, marked
 * as `kind` ("Header", "Watermark", "Background") so it can be removed again. */
int fo_stamp_end(fo_ctx *c, fo_stamp *st, const char *kind, int behind)
{
	pdf_page *page = st->page;
	pdf_document *doc = page->doc;
	pdf_obj *xobj = NULL, *pre = NULL, *post = NULL;
	fz_buffer *b = NULL;
	fz_var(xobj);
	fz_var(pre);
	fz_var(post);
	fz_var(b);
	fz_try(CTX)
	{
		pdf_obj *pobj = page->obj;
		pdf_obj *contents = pdf_dict_get(CTX, pobj, PDF_NAME(Contents));
		pdf_obj *res, *xobjs, *arr;
		fz_matrix ctm, m;
		char name[64];
		int n = 1;
		fz_close_device(CTX, st->dev);
		xobj = pdf_new_xobject(CTX, doc, fz_make_rect(0, 0, st->w, st->h), fz_identity, st->res, st->contents);
		res = page_own_resources(CTX, doc, pobj);
		xobjs = pdf_dict_get(CTX, res, PDF_NAME(XObject));
		if (!xobjs)
			xobjs = pdf_dict_put_dict(CTX, res, PDF_NAME(XObject), 1);
		do
			fz_snprintf(name, sizeof name, "PgnStamp%s%d", kind, n++);
		while (pdf_dict_gets(CTX, xobjs, name));
		pdf_dict_puts(CTX, xobjs, name, xobj);

		/* The drawing is in page space as shown, y down; back to the PDF's own space. */
		pdf_page_transform(CTX, page, NULL, &ctm);
		m = fz_concat(fz_make_matrix(1, 0, 0, -1, 0, st->h), fz_invert_matrix(ctm));
		b = fz_new_buffer(CTX, 256);
		if (!strcmp(kind, "Watermark"))
		{
			pdf_obj *props = pdf_dict_get(CTX, res, PDF_NAME(Properties));
			if (!props)
				props = pdf_dict_put_dict(CTX, res, PDF_NAME(Properties), 1);
			pdf_dict_puts(CTX, props, "PgnWM", watermark_layer(CTX, doc));
			fz_append_string(CTX, b, "/OC /PgnWM BDC ");
		}
		fz_append_printf(CTX, b, "/Artifact <</Type /Pagination /Subtype /%s>> BDC q %g %g %g %g %g %g cm /%s Do Q EMC",
			stamp_subtype(kind), m.a, m.b, m.c, m.d, m.e, m.f, name);
		if (!strcmp(kind, "Watermark"))
			fz_append_string(CTX, b, " EMC");
		fz_append_byte(CTX, b, '\n');

		if (pdf_is_array(CTX, contents))
			arr = contents;
		else
		{
			arr = pdf_new_array(CTX, doc, 3);
			if (contents)
				pdf_array_push(CTX, arr, contents);
			pdf_dict_put_drop(CTX, pobj, PDF_NAME(Contents), arr);
		}
		if (behind)
		{
			post = add_stamp_stream(CTX, doc, kind, b);
			pdf_array_insert(CTX, arr, post, 0);
		}
		else
		{
			/* The page's own content runs inside q … Q, so the state it leaves can't move the stamp. */
			fz_buffer *q = fz_new_buffer_from_copied_data(CTX, (const unsigned char *)"q\n", 2);
			fz_try(CTX)
				pre = add_stamp_stream(CTX, doc, kind, q);
			fz_always(CTX)
				fz_drop_buffer(CTX, q);
			fz_catch(CTX)
				fz_rethrow(CTX);
			fz_drop_buffer(CTX, b);
			b = NULL;
			b = fz_new_buffer(CTX, 256);
			fz_append_string(CTX, b, "Q\n");
			if (!strcmp(kind, "Watermark"))
				fz_append_string(CTX, b, "/OC /PgnWM BDC ");
			fz_append_printf(CTX, b, "/Artifact <</Type /Pagination /Subtype /%s>> BDC q %g %g %g %g %g %g cm /%s Do Q EMC",
				stamp_subtype(kind), m.a, m.b, m.c, m.d, m.e, m.f, name);
			if (!strcmp(kind, "Watermark"))
				fz_append_string(CTX, b, " EMC");
			fz_append_byte(CTX, b, '\n');
			post = add_stamp_stream(CTX, doc, kind, b);
			pdf_array_insert(CTX, arr, pre, 0);
			pdf_array_push(CTX, arr, post);
		}
	}
	fz_always(CTX)
	{
		pdf_drop_obj(CTX, xobj);
		pdf_drop_obj(CTX, pre);
		pdf_drop_obj(CTX, post);
		fz_drop_buffer(CTX, b);
		fz_drop_device(CTX, st->dev);
		st->dev = NULL;
		pdf_drop_obj(CTX, st->res);
		fz_drop_buffer(CTX, st->contents);
		fz_free(CTX, st);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}


/* ---------------------------------------------------------------- editing text */

static fz_stext_page *paragraphs_of(fz_context *ctx, fz_display_list *l)
{
	fz_stext_options opts;
	fz_init_stext_options(ctx, &opts);
	/* Pictures kept, only to count them: a paragraph's "z" says how many were drawn before it. */
	opts.flags |= FZ_STEXT_PARAGRAPH_BREAK | FZ_STEXT_PRESERVE_IMAGES;
	return fz_new_stext_page_from_display_list(ctx, l, &opts);
}

/* A paragraph's text: its lines joined by spaces; a word broken at a line's end ("exam-" "ple") joined again. */
/* 1 bold, 2 italic. */
static int letter_style(fz_context *ctx, fz_stext_char *ch)
{
	return ch->font ? (fz_font_is_bold(ctx, ch->font) ? 1 : 0) | (fz_font_is_italic(ctx, ch->font) ? 2 : 0) : 0;
}

/* A paragraph's text, lines joined. With `styles`, one byte per letter written: its letter_style (a joining space
 * takes the style of the letter before it). */
static void paragraph_text(fz_context *ctx, fz_buffer *out, fz_buffer *styles, fz_stext_line **lines, int nlines)
{
	for (int li = 0; li < nlines; li++)
	{
		fz_stext_line *line = lines[li];
		fz_stext_char *ch, *last = NULL;
		if (!line->first_char)
			continue;
		if (out->len)
		{
			/* After a hyphen and before a small letter: the same word. */
			int hyphen = out->data[out->len - 1] == '-';
			int lower = line->first_char->c >= 'a' && line->first_char->c <= 'z';
			if (hyphen && lower)
			{
				out->len--;
				if (styles && styles->len)
					styles->len--;
			}
			else if (out->data[out->len - 1] != ' ')
			{
				fz_append_byte(ctx, out, ' ');
				if (styles)
					fz_append_byte(ctx, styles, styles->len ? styles->data[styles->len - 1] : 0);
			}
		}
		for (ch = line->first_char; ch; ch = ch->next)
			last = ch;
		for (ch = line->first_char; ch; ch = ch->next)
			if (!(ch == last && ch->c == ' '))
			{
				fz_append_rune(ctx, out, ch->c);
				if (styles)
					fz_append_byte(ctx, styles, (unsigned char)letter_style(ctx, ch));
			}
	}
}

/* The text in runs of one style, [[text, style], ...], when it has more than one; else nothing. A space between
 * two runs goes with the one before. */
static void style_runs_json(fz_context *ctx, fz_buffer *buf, const char *text, const fz_buffer *styles)
{
	size_t i = 0, n = styles->len, start;
	int runs = 0;
	for (size_t k = 1; k < n; k++)
		runs += styles->data[k] != styles->data[k - 1];
	if (!runs)
		return;
	fz_append_string(ctx, buf, ",\"u\":[");
	for (size_t k = 0; k < n;)
	{
		unsigned char st = styles->data[k];
		const char *from = text + i;
		start = k;
		while (k < n && styles->data[k] == st)
		{
			int c;
			i += fz_chartorune(&c, text + i);
			k++;
		}
		fz_append_string(ctx, buf, start ? ",[" : "[");
		{
			char *piece = fz_malloc(ctx, (text + i - from) + 1);
			memcpy(piece, from, text + i - from);
			piece[text + i - from] = 0;
			fz_try(ctx)
				json_str(ctx, buf, piece);
			fz_always(ctx)
				fz_free(ctx, piece);
			fz_catch(ctx)
				fz_rethrow(ctx);
		}
		fz_append_printf(ctx, buf, ",%d]", st);
	}
	fz_append_byte(ctx, buf, ']');
}

/* How a paragraph's lines line up: l(eft), r(ight), c(entre) or j(ustified). */
static char paragraph_align(fz_stext_line **lines, int nlines)
{
	float l0 = 1e9f, l1 = -1e9f, r0 = 1e9f, r1 = -1e9f, c0 = 1e9f, c1 = -1e9f, rj0 = 1e9f, rj1 = -1e9f;
	int n = 0;
	for (; n < nlines; n++)
	{
		fz_rect r = lines[n]->bbox;
		float c = (r.x0 + r.x1) / 2;
		l0 = fz_min(l0, r.x0), l1 = fz_max(l1, r.x0);
		r0 = fz_min(r0, r.x1), r1 = fz_max(r1, r.x1);
		c0 = fz_min(c0, c), c1 = fz_max(c1, c);
		if (n + 1 < nlines)
			rj0 = fz_min(rj0, r.x1), rj1 = fz_max(rj1, r.x1);
	}
	if (n < 2)
		return 'l';
	if (l1 - l0 < 2 && n >= 3 && rj1 - rj0 < 2)
		return 'j';
	if (l1 - l0 < 2)
		return 'l';
	if (r1 - r0 < 2)
		return 'r';
	if (c1 - c0 < 3)
		return 'c';
	return 'l';
}

/* A figure on its own ("1,234.50", "(12)", "8.06%"): set against the right, as table columns of figures are. */
static int figure_text(const char *t)
{
	int digits = 0;
	for (; *t; t++)
	{
		if (*t >= '0' && *t <= '9')
			digits++;
		else if (!strchr(" ,.%()+-", *t))
			return 0;
	}
	return digits > 0;
}

/* Which of a block's lines edit together. A block of prose is one paragraph; one whose lines sit side by side on
 * a baseline (a table row the text finder took for one block) is split into cells, lines stacked over each other
 * (overlapping across, close down) staying together. Writes each line's cell (0 up) and returns how many. */
static int paragraph_cells(fz_stext_line **lines, int n, int *cell)
{
	int side = 0, count = 0;
	for (int i = 0; i < n && !side; i++)
		for (int j = i + 1; j < n && !side; j++)
		{
			fz_rect a = lines[i]->bbox, b = lines[j]->bbox;
			float h = fz_min(a.y1 - a.y0, b.y1 - b.y0);
			side = fabsf((a.y0 + a.y1) - (b.y0 + b.y1)) / 2 < 0.4f * h && (b.x0 >= a.x1 || a.x0 >= b.x1);
		}
	for (int i = 0; i < n; i++)
		cell[i] = side ? i : 0;
	if (!side)
		return 1;
	for (int i = 0; i < n; i++)
		for (int j = i + 1; j < n; j++)
		{
			fz_rect a = lines[i]->bbox, b = lines[j]->bbox;
			float over = fz_min(a.x1, b.x1) - fz_max(a.x0, b.x0);
			float gap = fz_max(a.y0, b.y0) - fz_min(a.y1, b.y1);
			if (cell[i] != cell[j] && over > 0.3f * fz_min(a.x1 - a.x0, b.x1 - b.x0) && gap < 0.8f * fz_max(a.y1 - a.y0, b.y1 - b.y0))
			{
				int from = cell[j], to = cell[i];
				for (int k = 0; k < n; k++)
					if (cell[k] == from)
						cell[k] = to;
			}
		}
	/* Numbered 0, 1, 2… in the order they first appear. */
	for (int i = 0; i < n; i++)
		if (cell[i] >= count)
		{
			int from = cell[i];
			for (int k = i; k < n; k++)
				if (cell[k] == from)
					cell[k] = -1 - count;
			count++;
		}
	for (int i = 0; i < n; i++)
		cell[i] = -1 - cell[i];
	return count;
}

/* One paragraph to edit: these lines (in order). `cellular`: a cell of a table row, so a lone figure is set right. */
static void paragraph_json(fz_context *ctx, fz_buffer *buf, fz_buffer *text, fz_buffer *styles, fz_stext_line **lines, int nlines,
	int cellular, const float o[4], int *n, int pics)
{
	fz_stext_char *first = NULL;
	fz_rect box = fz_empty_rect;
	float lead = 0, prev = 0;
	char align;
	for (int i = 0; i < nlines && !first; i++)
		for (fz_stext_char *ch = lines[i]->first_char; ch && !first; ch = ch->next)
			if (ch->c != ' ')
				first = ch;
	if (!first)
		return;
	fz_clear_buffer(ctx, text);
	fz_clear_buffer(ctx, styles);
	paragraph_text(ctx, text, styles, lines, nlines);
	fz_terminate_buffer(ctx, text);
	align = paragraph_align(lines, nlines);
	if (cellular && nlines == 1 && figure_text(fz_string_from_buffer(ctx, text)))
		align = 'r';
	for (int i = 0; i < nlines; i++)
		box = fz_union_rect(box, lines[i]->bbox);
	if ((*n)++)
		fz_append_byte(ctx, buf, ',');
	fz_append_string(ctx, buf, "{\"r\":");
	put_bbox(ctx, buf, box, o);
	fz_append_string(ctx, buf, ",\"l\":[");
	for (int i = 0; i < nlines; i++)
	{
		fz_stext_line *line = lines[i];
		float base = line->first_char ? line->first_char->origin.y : line->bbox.y1;
		if (i)
			lead += base - prev;
		prev = base;
		fz_append_printf(ctx, buf, "%s[%.2f,%.2f,%.2f,%.2f,%.2f]", i ? "," : "",
			line->bbox.x0 - o[0], line->bbox.y0 - o[1], line->bbox.x1 - o[0], line->bbox.y1 - o[1], base - o[1]);
	}
	fz_append_printf(ctx, buf, "],\"z\":%d,\"s\":%.2f,\"lead\":%.2f,\"c\":\"#%06x\",\"b\":%d,\"i\":%d,\"serif\":%d,\"mono\":%d,\"a\":\"%c\",\"font\":",
		pics, first->size, nlines > 1 ? lead / (nlines - 1) : first->size * 1.2f, first->argb & 0xffffff,
		fz_font_is_bold(ctx, first->font), fz_font_is_italic(ctx, first->font),
		fz_font_is_serif(ctx, first->font), fz_font_is_monospaced(ctx, first->font), align);
	json_str(ctx, buf, fz_font_name(ctx, first->font));
	fz_append_string(ctx, buf, ",\"t\":");
	json_str(ctx, buf, fz_string_from_buffer(ctx, text));
	style_runs_json(ctx, buf, fz_string_from_buffer(ctx, text), styles);
	fz_append_byte(ctx, buf, '}');
}

static void paragraphs_json(fz_context *ctx, fz_buffer *buf, fz_buffer *text, fz_buffer *styles, fz_stext_block *b, const float o[4], int *n, int *pics)
{
	for (; b; b = b->next)
	{
		fz_stext_line **lines = NULL, **cell = NULL;
		int *which = NULL, count = 0, cells;
		if (b->type == FZ_STEXT_BLOCK_STRUCT && b->u.s.down)
		{
			paragraphs_json(ctx, buf, text, styles, b->u.s.down->first_block, o, n, pics);
			continue;
		}
		if (b->type == FZ_STEXT_BLOCK_IMAGE && b->u.i.image)
			(*pics)++;
		if (b->type != FZ_STEXT_BLOCK_TEXT || !b->u.t.first_line)
			continue;
		for (fz_stext_line *line = b->u.t.first_line; line; line = line->next)
			count++;
		fz_var(lines);
		fz_var(cell);
		fz_var(which);
		fz_try(ctx)
		{
			int k = 0;
			lines = fz_malloc(ctx, count * sizeof(*lines));
			cell = fz_malloc(ctx, count * sizeof(*cell));
			which = fz_malloc(ctx, count * sizeof(*which));
			for (fz_stext_line *line = b->u.t.first_line; line; line = line->next)
				lines[k++] = line;
			cells = paragraph_cells(lines, count, which);
			for (int c = 0; c < cells; c++)
			{
				int m = 0;
				for (int i = 0; i < count; i++)
					if (which[i] == c)
						cell[m++] = lines[i];
				paragraph_json(ctx, buf, text, styles, cell, m, cells > 1, o, n, *pics);
			}
		}
		fz_always(ctx)
		{
			fz_free(ctx, lines);
			fz_free(ctx, cell);
			fz_free(ctx, which);
		}
		fz_catch(ctx)
			fz_rethrow(ctx);
	}
}

char *fo_paragraphs_json(fo_ctx *c, fo_list *l, const float b[4])
{
	fz_stext_page *t = NULL;
	fz_buffer *buf = NULL, *text = NULL, *styles = NULL;
	char *s = NULL;
	fz_var(t);
	fz_var(buf);
	fz_var(text);
	fz_var(styles);
	fz_try(CTX)
	{
		int n = 0, pics = 0;
		t = paragraphs_of(CTX, (fz_display_list *)l);
		buf = fz_new_buffer(CTX, 4096);
		text = fz_new_buffer(CTX, 256);
		styles = fz_new_buffer(CTX, 256);
		fz_append_byte(CTX, buf, '[');
		paragraphs_json(CTX, buf, text, styles, t->first_block, b, &n, &pics);
		fz_append_byte(CTX, buf, ']');
		s = buffer_to_string(CTX, buf);
	}
	fz_always(CTX)
	{
		fz_drop_stext_page(CTX, t);
		fz_drop_buffer(CTX, buf);
		fz_drop_buffer(CTX, text);
		fz_drop_buffer(CTX, styles);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

/* The paragraph's own faces: the first font (with its file) of each style (letter_style) among the letters inside
 * its lines (4 numbers each), kept. */
static void paragraph_faces(fz_context *ctx, fz_stext_block *b, const float *lines, int nlines, fz_font *faces[4])
{
	for (; b; b = b->next)
	{
		if (b->type == FZ_STEXT_BLOCK_STRUCT && b->u.s.down)
		{
			paragraph_faces(ctx, b->u.s.down->first_block, lines, nlines, faces);
			continue;
		}
		if (b->type != FZ_STEXT_BLOCK_TEXT)
			continue;
		for (fz_stext_line *line = b->u.t.first_line; line; line = line->next)
			for (fz_stext_char *ch = line->first_char; ch; ch = ch->next)
			{
				fz_rect q = fz_rect_from_quad(ch->quad);
				float x = (q.x0 + q.x1) / 2, y = (q.y0 + q.y1) / 2;
				int k = letter_style(ctx, ch), inside = 0;
				if (faces[k] || !ch->font || !ch->font->buffer || ch->font->t3procs)
					continue;
				for (int i = 0; i < nlines && !inside; i++)
					inside = x >= lines[4 * i] && x <= lines[4 * i + 2] && y >= lines[4 * i + 1] && y <= lines[4 * i + 3];
				if (inside)
					faces[k] = fz_keep_font(ctx, ch->font);
			}
	}
}

/* The font of the letter nearest to p (page coordinates), kept; NULL if none. */
static fz_font *font_at(fz_context *ctx, fz_stext_block *b, fz_point p, float *best)
{
	fz_font *found = NULL;
	for (; b; b = b->next)
	{
		if (b->type == FZ_STEXT_BLOCK_STRUCT && b->u.s.down)
		{
			fz_font *f = font_at(ctx, b->u.s.down->first_block, p, best);
			if (f)
			{
				fz_drop_font(ctx, found);
				found = f;
			}
			continue;
		}
		if (b->type != FZ_STEXT_BLOCK_TEXT)
			continue;
		for (fz_stext_line *line = b->u.t.first_line; line; line = line->next)
			for (fz_stext_char *ch = line->first_char; ch; ch = ch->next)
			{
				fz_rect r = fz_rect_from_quad(ch->quad);
				float dx = fz_max(0, fz_max(r.x0 - p.x, p.x - r.x1)), dy = fz_max(0, fz_max(r.y0 - p.y, p.y - r.y1));
				float d = dx * dx + dy * dy;
				if (ch->c != ' ' && d < *best)
				{
					*best = d;
					fz_drop_font(ctx, found);
					found = fz_keep_font(ctx, ch->font);
				}
			}
	}
	return found;
}

/* Removes the text (only) within rects: pdf_redact_page with pictures and drawings left alone.
 * Redaction marks already on the page aren't applied (they're hidden from it meanwhile). */
static void remove_text_in(fz_context *ctx, pdf_page *page, const fz_rect *rects, int n)
{
	pdf_redact_options opts = { 0, PDF_REDACT_IMAGE_NONE, PDF_REDACT_LINE_ART_NONE, PDF_REDACT_TEXT_REMOVE };
	pdf_obj *annots = pdf_dict_get(ctx, page->obj, PDF_NAME(Annots));
	for (int i = 0; i < pdf_array_len(ctx, annots); i++)
	{
		pdf_obj *o = pdf_array_get(ctx, annots, i);
		if (pdf_name_eq(ctx, pdf_dict_get(ctx, o, PDF_NAME(Subtype)), PDF_NAME(Redact)))
			pdf_dict_puts_drop(ctx, o, "Subtype", pdf_new_name(ctx, "PaginautKeepRedact"));
	}
	fz_try(ctx)
	{
		for (int i = 0; i < n; i++)
		{
			pdf_annot *r = pdf_create_annot(ctx, page, PDF_ANNOT_REDACT);
			pdf_set_annot_rect(ctx, r, rects[i]);
			pdf_drop_annot(ctx, r);
		}
		if (n)
		{
			pdf_obj *saved = stamps_aside(ctx, page);
			fz_try(ctx)
			{
				pdf_redact_page(ctx, page->doc, page, &opts);
				stamps_back(ctx, page, saved);
			}
			fz_always(ctx)
				pdf_drop_obj(ctx, saved);
			fz_catch(ctx)
				fz_rethrow(ctx);
		}
	}
	fz_always(ctx)
	{
		annots = pdf_dict_get(ctx, page->obj, PDF_NAME(Annots));
		for (int i = 0; i < pdf_array_len(ctx, annots); i++)
		{
			pdf_obj *o = pdf_array_get(ctx, annots, i);
			if (!strcmp(pdf_to_name(ctx, pdf_dict_get(ctx, o, PDF_NAME(Subtype))), "PaginautKeepRedact"))
				pdf_dict_put(ctx, o, PDF_NAME(Subtype), PDF_NAME(Redact));
		}
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* Draws `list` on the page (page coordinates relative to its origin, y down) as new
 * page content on top: a form object named Pgn<prefix>n, placed by a small stream at
 * the end; the page's own content is wrapped in q … Q once so its state can't move it. */
static void add_page_drawing(fz_context *ctx, pdf_page *page, fz_display_list *list, fz_matrix m, const char *prefix)
{
	pdf_document *doc = page->doc;
	fz_rect b = fz_bound_page(ctx, &page->super);
	float w = b.x1 - b.x0, h = b.y1 - b.y0;
	fz_device *dev = NULL;
	pdf_obj *res = NULL, *xobj = NULL, *pre = NULL, *post = NULL;
	fz_buffer *contents = NULL, *cmd = NULL;
	fz_var(dev);
	fz_var(res);
	fz_var(xobj);
	fz_var(pre);
	fz_var(post);
	fz_var(contents);
	fz_var(cmd);
	fz_try(ctx)
	{
		pdf_obj *pobj = page->obj, *pres, *xobjs, *arr, *cont;
		fz_matrix ctm, place;
		char name[64];
		int k = 1;
		dev = pdf_page_write(ctx, doc, fz_make_rect(0, 0, w, h), &res, &contents);
		fz_run_display_list(ctx, list, dev, m, fz_infinite_rect, NULL);
		fz_close_device(ctx, dev);
		xobj = pdf_new_xobject(ctx, doc, fz_make_rect(0, 0, w, h), fz_identity, res, contents);
		/* It covers the whole page: a picture in it can move anywhere on the page (see fo_pdf_picture_edit). */
		pdf_dict_puts_drop(ctx, xobj, "PaginautDrawing", PDF_TRUE);
		pres = page_own_resources(ctx, doc, pobj);
		xobjs = pdf_dict_get(ctx, pres, PDF_NAME(XObject));
		if (!xobjs)
			xobjs = pdf_dict_put_dict(ctx, pres, PDF_NAME(XObject), 1);
		do
			fz_snprintf(name, sizeof name, "Pgn%s%d", prefix, k++);
		while (pdf_dict_gets(ctx, xobjs, name));
		pdf_dict_puts(ctx, xobjs, name, xobj);
		pdf_page_transform(ctx, page, NULL, &ctm);
		place = fz_concat(fz_make_matrix(1, 0, 0, -1, 0, h), fz_invert_matrix(ctm));

		cont = pdf_dict_get(ctx, pobj, PDF_NAME(Contents));
		if (pdf_is_array(ctx, cont))
			arr = cont;
		else
		{
			arr = pdf_new_array(ctx, doc, 3);
			if (cont)
				pdf_array_push(ctx, arr, cont);
			pdf_dict_put_drop(ctx, pobj, PDF_NAME(Contents), arr);
		}
		{
			int wrapped = 0;
			for (int i = 0; i < pdf_array_len(ctx, arr) && !wrapped; i++)
				wrapped = pdf_dict_gets(ctx, pdf_array_get(ctx, arr, i), "PaginautWrap") != NULL;
			if (!wrapped)
			{
				fz_buffer *q = NULL;
				pdf_obj *d1 = NULL, *d2 = NULL;
				fz_var(q);
				fz_var(d1);
				fz_var(d2);
				fz_try(ctx)
				{
					d1 = pdf_new_dict(ctx, doc, 1);
					d2 = pdf_new_dict(ctx, doc, 1);
					pdf_dict_puts_drop(ctx, d1, "PaginautWrap", PDF_TRUE);
					pdf_dict_puts_drop(ctx, d2, "PaginautWrap", PDF_TRUE);
					q = fz_new_buffer_from_copied_data(ctx, (const unsigned char *)"q\n", 2);
					pre = pdf_add_stream(ctx, doc, q, d1, 0);
					pdf_array_insert(ctx, arr, pre, 0);
					fz_clear_buffer(ctx, q);
					fz_append_string(ctx, q, "Q\n");
					post = pdf_add_stream(ctx, doc, q, d2, 0);
					pdf_array_push(ctx, arr, post);
					pdf_drop_obj(ctx, post);
					post = NULL;
				}
				fz_always(ctx)
				{
					fz_drop_buffer(ctx, q);
					pdf_drop_obj(ctx, d1);
					pdf_drop_obj(ctx, d2);
				}
				fz_catch(ctx)
					fz_rethrow(ctx);
			}
		}
		cmd = fz_new_buffer(ctx, 128);
		fz_append_printf(ctx, cmd, "q %g %g %g %g %g %g cm /%s Do Q\n", place.a, place.b, place.c, place.d, place.e, place.f, name);
		post = pdf_add_stream(ctx, doc, cmd, NULL, 0);
		pdf_array_push(ctx, arr, post);
	}
	fz_always(ctx)
	{
		fz_drop_device(ctx, dev);
		pdf_drop_obj(ctx, res);
		pdf_drop_obj(ctx, xobj);
		pdf_drop_obj(ctx, pre);
		pdf_drop_obj(ctx, post);
		fz_drop_buffer(ctx, contents);
		fz_drop_buffer(ctx, cmd);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* The first letter's baseline and left edge in a display list (y down). */
static int first_origin(fz_context *ctx, fz_display_list *list, fz_point *at)
{
	fz_stext_page *t = NULL;
	int found = 0;
	fz_var(t);
	fz_try(ctx)
	{
		t = fz_new_stext_page_from_display_list(ctx, list, NULL);
		for (fz_stext_block *b = t->first_block; b && !found; b = b->next)
			if (b->type == FZ_STEXT_BLOCK_TEXT)
				for (fz_stext_line *line = b->u.t.first_line; line && !found; line = line->next)
					if (line->first_char)
					{
						at->x = line->bbox.x0;
						at->y = line->first_char->origin.y;
						found = 1;
					}
	}
	fz_always(ctx)
		fz_drop_stext_page(ctx, t);
	fz_catch(ctx)
		fz_rethrow(ctx);
	return found;
}

/* How far text set at `x` in a box `width` wide has to move sideways to stay on the page (`page_w` wide), when a word
 * wider than its box sticks out of it. 0 when none does: text that wraps stays where the paragraph was. */
static float keep_on_page(fz_context *ctx, fz_display_list *list, float x, float width, float page_w)
{
	fz_rect b = fz_empty_rect;
	fz_device *dev = fz_new_bbox_device(ctx, &b);
	fz_try(ctx)
	{
		fz_run_display_list(ctx, list, dev, fz_identity, fz_infinite_rect, NULL);
		fz_close_device(ctx, dev);
	}
	fz_always(ctx)
		fz_drop_device(ctx, dev);
	fz_catch(ctx)
		fz_rethrow(ctx);
	if (fz_is_empty_rect(b) || (b.x0 >= -1 && b.x1 <= width + 1))
		return 0;
	if (b.x1 - b.x0 > page_w)
		fz_throw(ctx, FZ_ERROR_ARGUMENT, "a word in it is wider than the page");
	if (x + b.x0 < 0)
		return -(x + b.x0);
	if (x + b.x1 > page_w)
		return page_w - (x + b.x1);
	return 0;
}

int fo_edit_text(fo_ctx *c, fo_page *p, const float *lines, int nlines, const float probe[2], const char *html, const char *css,
	float x, float baseline, float width)
{
	pdf_page *page = pdf_page_from_fz_page(CTX, (fz_page *)p);
	fz_stext_page *t = NULL;
	fz_font *orig = NULL;
	fz_archive *arch = NULL;
	fz_buffer *hbuf = NULL;
	fz_story *story = NULL;
	fz_display_list *list = NULL;
	fz_device *dev = NULL;
	fz_rect *rects = NULL;
	char *fullcss = NULL;
	fz_font *faces[4] = { NULL, NULL, NULL, NULL };
	int began = 0;
	if (!page)
	{
		snprintf(c->err, sizeof c->err, "not a PDF page");
		return -1;
	}
	fz_var(t);
	fz_var(orig);
	fz_var(arch);
	fz_var(hbuf);
	fz_var(story);
	fz_var(list);
	fz_var(dev);
	fz_var(rects);
	fz_var(fullcss);
	fz_var(faces);
	fz_var(began);
	fz_try(CTX)
	{
		fz_rect filled, sheet;
		fz_point at;
		float best = 1e12f;
		size_t cl;

		/* The paragraph's own fonts, if the new text can be set in them (the HTML engine falls back
		 * letter by letter to a close font for anything they lack): each face it uses (regular, bold,
		 * italic, bold italic) with its real weight and style, so bold words stay in its bold face. */
		t = fz_new_stext_page_from_page(CTX, (fz_page *)p, NULL);
		orig = font_at(CTX, t->first_block, fz_make_point(probe[0], probe[1]), &best);
		paragraph_faces(CTX, t->first_block, lines, nlines, faces);
		if (orig && orig->buffer && !orig->t3procs && !faces[(fz_font_is_bold(CTX, orig) ? 1 : 0) | (fz_font_is_italic(CTX, orig) ? 2 : 0)])
			faces[(fz_font_is_bold(CTX, orig) ? 1 : 0) | (fz_font_is_italic(CTX, orig) ? 2 : 0)] = fz_keep_font(CTX, orig);
		cl = strlen(css) + 1024;
		fullcss = fz_malloc(CTX, cl);
		fullcss[0] = 0;
		for (int k = 0; k < 4; k++)
		{
			char file[16], face[256];
			fz_buffer *data = NULL;
			if (!faces[0] && !faces[1] && !faces[2] && !faces[3])
				break;
			if (!arch)
				arch = fz_new_tree_archive(CTX, NULL);
			fz_snprintf(file, sizeof file, "face%d.font", k);
			if (faces[k])
				fz_tree_archive_add_buffer(CTX, arch, file, faces[k]->buffer);
			else
			{
				/* A style the paragraph's fonts don't have: the built-in font of its kind in that style (with only
				 * one face declared, the HTML engine would set bold words in the regular one). */
				static const char *base14[3][4] = {
					{ "Helvetica", "Helvetica-Bold", "Helvetica-Oblique", "Helvetica-BoldOblique" },
					{ "Times-Roman", "Times-Bold", "Times-Italic", "Times-BoldItalic" },
					{ "Courier", "Courier-Bold", "Courier-Oblique", "Courier-BoldOblique" },
				};
				fz_font *any = faces[0] ? faces[0] : faces[1] ? faces[1] : faces[2] ? faces[2] : faces[3];
				int kind = fz_font_is_monospaced(CTX, any) ? 2 : fz_font_is_serif(CTX, any) ? 1 : 0, size = 0;
				const unsigned char *bytes = fz_lookup_base14_font(CTX, base14[kind][k], &size);
				if (!bytes)
					continue;
				data = fz_new_buffer_from_shared_data(CTX, bytes, (size_t)size);
				fz_try(CTX)
					fz_tree_archive_add_buffer(CTX, arch, file, data);
				fz_always(CTX)
					fz_drop_buffer(CTX, data);
				fz_catch(CTX)
					fz_rethrow(CTX);
			}
			fz_snprintf(face, sizeof face, "@font-face{font-family:PgnOriginal;font-weight:%s;font-style:%s;src:url(%s)}",
				k & 1 ? "bold" : "normal", k & 2 ? "italic" : "normal", file);
			fz_strlcat(fullcss, face, cl);
		}
		fz_strlcat(fullcss, css, cl);
		if (arch)
		{
			fz_font *any = orig ? orig : faces[0] ? faces[0] : faces[1] ? faces[1] : faces[2] ? faces[2] : faces[3];
			char family[128];
			fz_snprintf(family, sizeof family, "p{font-family:PgnOriginal,%s}",
				fz_font_is_monospaced(CTX, any) ? "monospace" : fz_font_is_serif(CTX, any) ? "serif" : "sans-serif");
			fz_strlcat(fullcss, family, cl);
		}

		/* Laid out first, to line its first baseline up with the old one. */
		hbuf = fz_new_buffer_from_copied_data(CTX, (const unsigned char *)html, strlen(html));
		story = new_story(CTX, hbuf, fullcss, arch);
		fz_place_story(CTX, story, fz_make_rect(0, 0, width, 100000), &filled);
		sheet = fz_bound_page(CTX, (fz_page *)p);
		/* (Room on both sides: a long word sticks out on the left when it's set to the right.) */
		list = fz_new_display_list(CTX, fz_make_rect(-10000, 0, width + 10000, filled.y1));
		dev = fz_new_list_device(CTX, list);
		draw_story_text(CTX, story, dev, fz_identity, 1, 1);
		fz_close_device(CTX, dev);
		fz_drop_device(CTX, dev);
		dev = NULL;
		if (!first_origin(CTX, list, &at))
			at = fz_make_point(0, 0);
		x += keep_on_page(CTX, list, x, width, sheet.x1 - sheet.x0);

		pdf_begin_operation(CTX, page->doc, "Edit text");
		began = 1;
		/* The old text goes: each line's middle band, so letters of the lines above and below stay. */
		rects = fz_malloc(CTX, (nlines ? nlines : 1) * sizeof(fz_rect));
		for (int i = 0; i < nlines; i++)
		{
			const float *l = lines + 4 * i;
			float hgt = l[3] - l[1];
			rects[i] = fz_make_rect(l[0] - 0.5f, l[1] + hgt * 0.3f, l[2] + 0.5f, l[3] - hgt * 0.3f);
		}
		remove_text_in(CTX, page, rects, nlines);
		if (html[0])
			add_page_drawing(CTX, page, list, fz_translate(x, baseline - at.y), "Edit");
		pdf_end_operation(CTX, page->doc);
		began = 0;
	}
	fz_always(CTX)
	{
		fz_drop_device(CTX, dev);
		fz_drop_display_list(CTX, list);
		fz_drop_story(CTX, story);
		fz_drop_buffer(CTX, hbuf);
		fz_drop_archive(CTX, arch);
		fz_drop_font(CTX, orig);
		for (int k = 0; k < 4; k++)
			fz_drop_font(CTX, faces[k]);
		fz_drop_stext_page(CTX, t);
		fz_free(CTX, rects);
		fz_free(CTX, fullcss);
	}
	fz_catch(CTX)
	{
		if (began)
			abandon_step(CTX, page->doc);
		FAIL();
		return -1;
	}
	return 0;
}

/* ---------------------------------------------------------------- editing pictures */

struct picture_pick
{
	fz_rect target;
	fz_image *taken;
	fz_matrix ctm;
	/* What the picture was clipped to where it's drawn (PDF space). */
	fz_rect scissor;
	/* Drawn in the picture's place when it's moved or replaced (see fo_pdf_picture_edit); none: taken out. */
	fz_image *marker;
};

static fz_image *pick_picture(fz_context *ctx, void *opaque, fz_matrix ctm, const char *name, fz_image *image, fz_rect scissor)
{
	struct picture_pick *st = opaque;
	fz_rect r = fz_transform_rect(fz_unit_rect, ctm);
	(void)name;
	if (st->taken)
		return image;
	if (fabsf(r.x0 - st->target.x0) < 1.5f && fabsf(r.y0 - st->target.y0) < 1.5f && fabsf(r.x1 - st->target.x1) < 1.5f && fabsf(r.y1 - st->target.y1) < 1.5f)
	{
		st->taken = fz_keep_image(ctx, image);
		st->ctm = ctm;
		st->scissor = scissor;
		return st->marker ? fz_keep_image(ctx, st->marker) : NULL;
	}
	return image;
}

/* A picture no page has: 5 x 3 grey pixels from a counter, so each edit's marker is its own object. */
static fz_image *new_marker(fz_context *ctx)
{
	static int serial = 0;
	fz_pixmap *pix = fz_new_pixmap(ctx, fz_device_gray(ctx), 5, 3, NULL, 0);
	fz_image *img = NULL;
	fz_try(ctx)
	{
		unsigned int v = (unsigned int)++serial * 2654435761u ^ (unsigned int)time(NULL);
		for (int i = 0; i < 15; i++)
			pix->samples[i] = (unsigned char)(v >> (i % 4 * 8)) ^ (unsigned char)(i * 37);
		img = fz_new_image_from_pixmap(ctx, pix, NULL);
	}
	fz_always(ctx)
		fz_drop_pixmap(ctx, pix);
	fz_catch(ctx)
		fz_rethrow(ctx);
	return img;
}

/* A form Paginaut made that clips nothing on the page: a page drawing, or a picture's form. */
static int open_form(fz_context *ctx, pdf_obj *x)
{
	return pdf_dict_gets(ctx, x, "PaginautPicture") != NULL || pdf_dict_gets(ctx, x, "PaginautDrawing") != NULL;
}

/* Where obj is named as an XObject: in these resources or those of the forms they draw (a picture added by
 * Paginaut sits in one). Sets *dict to the XObject dictionary, and *open to whether every form on the way is
 * one of Paginaut's that clips nothing (another form's box could hide the picture moved); the name, or NULL. */
static const char *xobject_named(fz_context *ctx, pdf_obj *res, pdf_obj *obj, pdf_obj **dict, int *open, int depth)
{
	pdf_obj *xobjs = pdf_dict_get(ctx, res, PDF_NAME(XObject));
	for (int i = 0; i < pdf_dict_len(ctx, xobjs); i++)
		if (pdf_to_num(ctx, pdf_dict_get_val(ctx, xobjs, i)) == pdf_to_num(ctx, obj))
		{
			*dict = xobjs;
			*open = 1;
			return pdf_to_name(ctx, pdf_dict_get_key(ctx, xobjs, i));
		}
	for (int i = 0; depth < 8 && i < pdf_dict_len(ctx, xobjs); i++)
	{
		pdf_obj *x = pdf_dict_get_val(ctx, xobjs, i);
		const char *name;
		if (pdf_name_eq(ctx, pdf_dict_get(ctx, x, PDF_NAME(Subtype)), PDF_NAME(Form)) &&
			(name = xobject_named(ctx, pdf_dict_get(ctx, x, PDF_NAME(Resources)), obj, dict, open, depth + 1)))
		{
			*open = *open && open_form(ctx, x);
			return name;
		}
	}
	return NULL;
}

/* A form drawing picture `img` (an image object) with `m` taking its unit square to where it goes, from where
 * a picture was drawn at `at` (the form's matrix undoes that); an empty form when img is NULL. */
static pdf_obj *picture_form(fz_context *ctx, pdf_document *doc, pdf_obj *img, fz_matrix m, fz_matrix at)
{
	pdf_obj *res = NULL, *form = NULL;
	fz_buffer *buf = NULL;
	fz_var(res);
	fz_var(buf);
	fz_try(ctx)
	{
		res = pdf_new_dict(ctx, doc, 1);
		if (img)
			pdf_dict_put(ctx, pdf_dict_put_dict(ctx, res, PDF_NAME(XObject), 1), PDF_NAME(I), img);
		buf = fz_new_buffer_from_copied_data(ctx, (const unsigned char *)(img ? "/I Do" : ""), img ? 5 : 0);
		/* Bounded far out, so a later move of the picture inside it isn't cut off. */
		form = pdf_new_xobject(ctx, doc, fz_make_rect(-1e5f, -1e5f, 1e5f, 1e5f), fz_concat(m, fz_invert_matrix(at)), res, buf);
		pdf_dict_puts_drop(ctx, form, "PaginautPicture", PDF_TRUE);
	}
	fz_always(ctx)
	{
		pdf_drop_obj(ctx, res);
		fz_drop_buffer(ctx, buf);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
	return form;
}

/* action 0 deletes the picture at `target`, 1 moves or resizes it to `dest` (turned and
 * flipped as it was), 2 replaces it with the picture in data at `dest`, 3 adds that picture
 * at `dest`. Rectangles in page coordinates relative to the origin; one undo step. A moved or replaced picture
 * keeps its place among what the page draws (what was drawn over it still is), unless it was clipped so that its
 * new place would be cut off: then it goes on top, where it's seen whole. */
int fo_pdf_picture_edit(fo_ctx *c, fo_page *p, const float target[4], int action, const float dest[4], const unsigned char *data, size_t len)
{
	pdf_page *page = pdf_page_from_fz_page(CTX, (fz_page *)p);
	struct picture_pick st = { 0 };
	fz_image *img = NULL;
	fz_buffer *buf = NULL;
	fz_display_list *list = NULL;
	fz_device *dev = NULL;
	pdf_obj *saved = NULL, *marker_obj = NULL, *img_obj = NULL, *form = NULL;
	int began = 0;
	static const char *names[] = { "Delete picture", "Move picture", "Replace picture", "Add picture" };
	if (!page || action < 0 || action > 3)
	{
		snprintf(c->err, sizeof c->err, "not a PDF page");
		return -1;
	}
	fz_var(img);
	fz_var(buf);
	fz_var(list);
	fz_var(dev);
	fz_var(saved);
	fz_var(began);
	fz_var(st.taken);
	fz_var(st.marker);
	fz_var(marker_obj);
	fz_var(img_obj);
	fz_var(form);
	fz_try(CTX)
	{
		fz_rect d = fz_make_rect(dest[0], dest[1], dest[2], dest[3]);
		fz_rect o = fz_make_rect(target[0], target[1], target[2], target[3]);
		fz_matrix pagectm;
		/* The filter sees pictures in the PDF's own space (y up); these are in page space. */
		pdf_page_transform(CTX, page, NULL, &pagectm);
		pdf_begin_operation(CTX, page->doc, names[action]);
		began = 1;
		if (action < 3)
		{
			pdf_sanitize_filter_options sopts = { 0 };
			pdf_filter_factory filters[2] = { { pdf_new_sanitize_filter, &sopts }, { NULL, NULL } };
			pdf_filter_options fopts = { 0 };
			st.target = fz_transform_rect(o, fz_invert_matrix(pagectm));
			if (action >= 1)
			{
				/* Found again after filtering: adding an image the document has gives the same object. */
				st.marker = new_marker(CTX);
				marker_obj = pdf_add_image(CTX, page->doc, st.marker);
			}
			sopts.opaque = &st;
			sopts.image_filter = pick_picture;
			fopts.recurse = 0;
			fopts.instance_forms = 1;
			fopts.filters = filters;
			saved = stamps_aside(CTX, page);
			pdf_filter_page_contents(CTX, page->doc, page, &fopts);
			stamps_back(CTX, page, saved);
			if (!st.taken)
				fz_throw(CTX, FZ_ERROR_ARGUMENT, "that picture isn't part of the page itself (it may be a comment or a stamp)");
		}
		if (action >= 1)
		{
			fz_matrix m;
			if (action == 1)
			{
				/* The old placement, scaled and moved from the old box to the new one. */
				float sx = (d.x1 - d.x0) / fz_max(0.01f, o.x1 - o.x0), sy = (d.y1 - d.y0) / fz_max(0.01f, o.y1 - o.y0);
				img = fz_keep_image(CTX, st.taken);
				m = fz_concat(fz_concat(fz_concat(st.ctm, pagectm), fz_translate(-o.x0, -o.y0)), fz_concat(fz_scale(sx, sy), fz_translate(d.x0, d.y0)));
			}
			else
			{
				buf = fz_new_buffer_from_copied_data(CTX, data, len);
				img = fz_new_image_from_buffer(CTX, buf);
				m = fz_make_matrix(d.x1 - d.x0, 0, 0, d.y1 - d.y0, d.x0, d.y0);
			}
			{
				/* In the picture's place: the marker's resource becomes a form drawing it where it goes. */
				pdf_obj *xobjs = NULL;
				int open = 0;
				const char *name = xobject_named(CTX, pdf_dict_get(CTX, page->obj, PDF_NAME(Resources)), marker_obj, &xobjs, &open, 0);
				fz_matrix pdfm = fz_concat(m, fz_invert_matrix(pagectm));
				fz_rect goes = fz_transform_rect(fz_unit_rect, pdfm);
				int fits = fz_is_infinite_rect(st.scissor) || fz_contains_rect(fz_expand_rect(st.scissor, 1), goes);
				if (name && open && fits)
				{
					img_obj = pdf_add_image(CTX, page->doc, img);
					form = picture_form(CTX, page->doc, img_obj, pdfm, st.ctm);
					pdf_dict_puts(CTX, xobjs, name, form);
				}
				else
				{
					/* Cut off there (or not found): drawn nothing in its place, and on top instead. */
					if (name)
					{
						form = picture_form(CTX, page->doc, NULL, fz_identity, fz_identity);
						pdf_dict_puts(CTX, xobjs, name, form);
					}
					list = fz_new_display_list(CTX, d);
					dev = fz_new_list_device(CTX, list);
					fz_fill_image(CTX, dev, img, m, 1, fz_default_color_params);
					fz_close_device(CTX, dev);
					add_page_drawing(CTX, page, list, fz_identity, "Pic");
				}
			}
		}
		pdf_end_operation(CTX, page->doc);
		began = 0;
	}
	fz_always(CTX)
	{
		fz_drop_device(CTX, dev);
		fz_drop_display_list(CTX, list);
		fz_drop_image(CTX, img);
		fz_drop_image(CTX, st.taken);
		fz_drop_image(CTX, st.marker);
		fz_drop_buffer(CTX, buf);
		pdf_drop_obj(CTX, saved);
		pdf_drop_obj(CTX, marker_obj);
		pdf_drop_obj(CTX, img_obj);
		pdf_drop_obj(CTX, form);
	}
	fz_catch(CTX)
	{
		if (began)
			abandon_step(CTX, page->doc);
		FAIL();
		return -1;
	}
	return 0;
}

/* ---------------------------------------------------------------- redaction */

char *fo_pdf_redaction_pages_json(fo_ctx *c, fo_doc *d)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	fz_buffer *b = NULL;
	char *s = NULL;
	fz_var(b);
	fz_try(CTX)
	{
		int first = 1;
		b = fz_new_buffer(CTX, 64);
		fz_append_byte(CTX, b, '[');
		for (int i = 0; pdf && i < pdf_count_pages(CTX, pdf); i++)
		{
			pdf_obj *annots = pdf_dict_get(CTX, pdf_lookup_page_obj(CTX, pdf, i), PDF_NAME(Annots));
			int marks = 0;
			for (int k = 0; k < pdf_array_len(CTX, annots); k++)
				marks += pdf_name_eq(CTX, pdf_dict_get(CTX, pdf_array_get(CTX, annots, k), PDF_NAME(Subtype)), PDF_NAME(Redact));
			if (marks)
			{
				fz_append_printf(CTX, b, first ? "[%d,%d]" : ",[%d,%d]", i, marks);
				first = 0;
			}
		}
		fz_append_byte(CTX, b, ']');
		s = buffer_to_string(CTX, b);
	}
	fz_always(CTX)
		fz_drop_buffer(CTX, b);
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

/* Letters (not spaces) whose middle is inside any of the boxes. */
static int letters_in(fz_context *ctx, fz_page *p, const fz_rect *boxes, int n)
{
	fz_stext_page *t = NULL;
	int count = 0;
	fz_var(t);
	fz_try(ctx)
	{
		fz_stext_block *stack[32];
		int depth = 0;
		fz_stext_block *b;
		t = fz_new_stext_page_from_page(ctx, p, NULL);
		b = t->first_block;
		while (b || depth)
		{
			if (!b)
			{
				b = stack[--depth]->next;
				continue;
			}
			if (b->type == FZ_STEXT_BLOCK_STRUCT && b->u.s.down && depth < 32)
			{
				stack[depth++] = b;
				b = b->u.s.down->first_block;
				continue;
			}
			if (b->type == FZ_STEXT_BLOCK_TEXT)
				for (fz_stext_line *line = b->u.t.first_line; line; line = line->next)
					for (fz_stext_char *ch = line->first_char; ch; ch = ch->next)
					{
						fz_rect r = fz_rect_from_quad(ch->quad);
						fz_point m = fz_make_point((r.x0 + r.x1) / 2, (r.y0 + r.y1) / 2);
						if (ch->c == ' ')
							continue;
						for (int i = 0; i < n; i++)
							if (fz_is_point_inside_rect(m, boxes[i]))
							{
								count++;
								break;
							}
					}
			b = b->next;
		}
	}
	fz_always(ctx)
		fz_drop_stext_page(ctx, t);
	fz_catch(ctx)
		fz_rethrow(ctx);
	return count;
}

/* Applies the page's redaction marks: cover 0 removes what's under them (text, picture
 * pixels, drawings), 1 only covers it. Either way the boxes are drawn in rgb, with `label`
 * in each mark if given. Runs inside the caller's undo step. Returns the number of marks;
 * *left gets the letters still under them (0 when removing worked; covering leaves them). */
/* The text the boxes will take out, a line for each stretch of it. The same letters as MuPDF's redaction takes
 * (pdf_redact_text_filter): those that reach into a box by more than a tenth of their size. */
static char *text_to_remove(fz_context *ctx, fz_page *p, const fz_rect *boxes, int n)
{
	fz_stext_page *t = NULL;
	fz_buffer *buf = NULL;
	char *s = NULL;
	fz_var(t);
	fz_var(buf);
	fz_try(ctx)
	{
		fz_stext_block *stack[32];
		int depth = 0;
		fz_stext_block *b;
		buf = fz_new_buffer(ctx, 256);
		t = fz_new_stext_page_from_page(ctx, p, NULL);
		b = t->first_block;
		while (b || depth)
		{
			if (!b)
			{
				b = stack[--depth]->next;
				continue;
			}
			if (b->type == FZ_STEXT_BLOCK_STRUCT && b->u.s.down && depth < 32)
			{
				stack[depth++] = b;
				b = b->u.s.down->first_block;
				continue;
			}
			if (b->type == FZ_STEXT_BLOCK_TEXT)
				for (fz_stext_line *line = b->u.t.first_line; line; line = line->next)
				{
					int in = 0;
					for (fz_stext_char *ch = line->first_char; ch; ch = ch->next)
					{
						fz_rect r = fz_rect_from_quad(ch->quad);
						float w = (r.x1 - r.x0) / 10, h = (r.y1 - r.y0) / 10;
						int goes = 0;
						r.x0 += w, r.x1 -= w, r.y0 += h, r.y1 -= h;
						for (int i = 0; i < n && !goes; i++)
							goes = fz_is_valid_rect(fz_intersect_rect(r, boxes[i]));
						if (goes && ch->c >= 32)
							fz_append_rune(ctx, buf, ch->c);
						else if (in && !goes)
							fz_append_byte(ctx, buf, '\n');
						in = goes;
					}
					if (in)
						fz_append_byte(ctx, buf, '\n');
				}
			b = b->next;
		}
		s = buffer_to_string(ctx, buf);
	}
	fz_always(ctx)
	{
		fz_drop_stext_page(ctx, t);
		fz_drop_buffer(ctx, buf);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
	return s;
}

int fo_pdf_redact_apply(fo_ctx *c, fo_page *p, int cover, const float rgb[3], const char *label, int *left, char **removed)
{
	pdf_page *page = pdf_page_from_fz_page(CTX, (fz_page *)p);
	fz_rect *boxes = NULL, *marks = NULL;
	fz_display_list *list = NULL;
	fz_device *dev = NULL;
	fz_path *path = NULL;
	fz_buffer *html = NULL;
	fz_story *story = NULL;
	pdf_obj *saved = NULL;
	int nb = 0, nm = 0;
	*left = 0;
	*removed = NULL;
	if (!page)
	{
		snprintf(c->err, sizeof c->err, "not a PDF page");
		return -1;
	}
	fz_var(boxes);
	fz_var(marks);
	fz_var(list);
	fz_var(dev);
	fz_var(path);
	fz_var(html);
	fz_var(story);
	fz_var(saved);
	fz_try(CTX)
	{
		fz_rect b = fz_bound_page(CTX, (fz_page *)p);
		int cap = 16, mcap = 8;
		pdf_annot *a, *next;
		boxes = fz_malloc(CTX, cap * sizeof(fz_rect));
		marks = fz_malloc(CTX, mcap * sizeof(fz_rect));
		/* Where the marks are, before they're gone: each quad of a text mark, or its box. */
		for (a = pdf_first_annot(CTX, page); a; a = pdf_next_annot(CTX, a))
		{
			fz_rect whole = fz_empty_rect;
			int q;
			if (pdf_annot_type(CTX, a) != PDF_ANNOT_REDACT)
				continue;
			q = pdf_annot_has_quad_points(CTX, a) ? pdf_annot_quad_point_count(CTX, a) : 0;
			for (int i = 0; i < (q ? q : 1); i++)
			{
				fz_rect r = q ? fz_rect_from_quad(pdf_annot_quad_point(CTX, a, i)) : pdf_annot_rect(CTX, a);
				if (nb == cap)
					boxes = fz_realloc(CTX, boxes, (cap *= 2) * sizeof(fz_rect));
				boxes[nb++] = r;
				whole = fz_union_rect(whole, r);
			}
			if (nm == mcap)
				marks = fz_realloc(CTX, marks, (mcap *= 2) * sizeof(fz_rect));
			marks[nm++] = whole;
		}
		if (nm && cover)
		{
			for (a = pdf_first_annot(CTX, page); a; a = next)
			{
				next = pdf_next_annot(CTX, a);
				if (pdf_annot_type(CTX, a) == PDF_ANNOT_REDACT)
					pdf_delete_annot(CTX, page, a);
			}
			/* Counted too, to say plainly the text is still there. */
			*left = letters_in(CTX, (fz_page *)p, boxes, nb);
		}
		else if (nm)
		{
			pdf_redact_options opts = { 0, PDF_REDACT_IMAGE_PIXELS, PDF_REDACT_LINE_ART_REMOVE_IF_COVERED, PDF_REDACT_TEXT_REMOVE };
			*removed = text_to_remove(CTX, (fz_page *)p, boxes, nb);
			saved = stamps_aside(CTX, page);
			pdf_redact_page(CTX, page->doc, page, &opts);
			stamps_back(CTX, page, saved);
			/* Checked: nothing readable may be left under the boxes. */
			*left = letters_in(CTX, (fz_page *)p, boxes, nb);
		}

		/* The boxes, as part of the page (relative to its origin, as add_page_drawing draws). */
		if (nm)
		{
		list = fz_new_display_list(CTX, fz_make_rect(0, 0, b.x1 - b.x0, b.y1 - b.y0));
		dev = fz_new_list_device(CTX, list);
		path = fz_new_path(CTX);
		for (int i = 0; i < nb; i++)
			fz_rectto(CTX, path, boxes[i].x0 - b.x0, boxes[i].y0 - b.y0, boxes[i].x1 - b.x0, boxes[i].y1 - b.y0);
		fz_fill_path(CTX, dev, path, 0, fz_identity, fz_device_rgb(CTX), rgb, 1, fz_default_color_params);
		if (label && label[0])
		{
			/* Light text on a dark box, dark on a light one. */
			float lum = 0.3f * rgb[0] + 0.59f * rgb[1] + 0.11f * rgb[2];
			for (int i = 0; i < nm; i++)
			{
				fz_rect r = marks[i], filled;
				float h = r.y1 - r.y0, w = r.x1 - r.x0, size = fz_min(12, h * 0.62f);
				char css[160];
				if (h < 5 || w < 12)
					continue;
				fz_snprintf(css, sizeof css, "p{margin:0;text-align:center;font-family:sans-serif;font-weight:bold;font-size:%gpt;line-height:1;color:%s}",
					size, lum < 0.5f ? "#ffffff" : "#000000");
				html = fz_new_buffer(CTX, 64);
				fz_append_string(CTX, html, "<p>");
				for (const char *s = label; *s; s++)
				{
					if (*s == '<')
						fz_append_string(CTX, html, "&lt;");
					else if (*s == '&')
						fz_append_string(CTX, html, "&amp;");
					else
						fz_append_byte(CTX, html, *s);
				}
				fz_append_string(CTX, html, "</p>");
				story = new_story(CTX, html, css, NULL);
				fz_place_story(CTX, story, fz_make_rect(0, 0, w, 1000), &filled);
				draw_story_text(CTX, story, dev, fz_translate(r.x0 - b.x0, r.y0 - b.y0 + (h - (filled.y1 - filled.y0)) / 2), 1, 0);
				fz_drop_story(CTX, story);
				story = NULL;
				fz_drop_buffer(CTX, html);
				html = NULL;
			}
		}
		fz_close_device(CTX, dev);
		add_page_drawing(CTX, page, list, fz_identity, "Redact");
		}
	}
	fz_always(CTX)
	{
		fz_drop_story(CTX, story);
		fz_drop_buffer(CTX, html);
		fz_drop_path(CTX, path);
		fz_drop_device(CTX, dev);
		fz_drop_display_list(CTX, list);
		pdf_drop_obj(CTX, saved);
		fz_free(CTX, boxes);
		fz_free(CTX, marks);
	}
	fz_catch(CTX)
	{
		FAIL();
		fo_free(c, *removed);
		*removed = NULL;
		return -1;
	}
	return nm;
}

/* ---------------------------------------------------------------- sanitize */

static int drop_invisible_text(fz_context *ctx, void *opaque, int *ucsbuf, int ucslen, fz_matrix trm, fz_matrix ctm, fz_rect bbox, int tr, float ca, float CA)
{
	int *count = opaque;
	int invisible = tr == 3 || tr == 7 || (tr == 0 && ca == 0) || (tr == 1 && CA == 0) || (tr == 2 && ca == 0 && CA == 0);
	(void)ucsbuf;
	(void)trm;
	(void)ctm;
	(void)bbox;
	if (invisible)
		*count += ucslen;
	return invisible;
}

/* Drops JavaScript actions from a dictionary's A (if it's JavaScript) and AA entries. */
static int drop_scripts_in(fz_context *ctx, pdf_obj *dict)
{
	int n = 0;
	pdf_obj *a = pdf_dict_get(ctx, dict, PDF_NAME(A));
	if (a && pdf_name_eq(ctx, pdf_dict_get(ctx, a, PDF_NAME(S)), PDF_NAME(JavaScript)))
	{
		pdf_dict_del(ctx, dict, PDF_NAME(A));
		n++;
	}
	if (pdf_dict_get(ctx, dict, PDF_NAME(AA)))
	{
		pdf_dict_del(ctx, dict, PDF_NAME(AA));
		n++;
	}
	return n;
}

/* Scripts on the form's fields themselves: a field with several boxes keeps its scripts on the field, not on
 * the boxes the pages list, so going through the pages' annotations misses them. */
static int drop_field_scripts(fz_context *ctx, pdf_obj *fields, int depth)
{
	int n = 0;
	if (depth > 32)
		return 0;
	for (int i = 0; i < pdf_array_len(ctx, fields); i++)
	{
		pdf_obj *f = pdf_array_get(ctx, fields, i);
		if (pdf_mark_obj(ctx, f))
			continue;
		fz_try(ctx)
		{
			n += drop_scripts_in(ctx, f);
			n += drop_field_scripts(ctx, pdf_dict_get(ctx, f, PDF_NAME(Kids)), depth + 1);
		}
		fz_always(ctx)
			pdf_unmark_obj(ctx, f);
		fz_catch(ctx)
			fz_rethrow(ctx);
	}
	return n;
}

/* Scripts run by clicking a bookmark. (A bookmark that only ran a script stays, and does nothing.) */
static int drop_outline_scripts(fz_context *ctx, pdf_obj *item, int depth)
{
	int n = 0, guard = 0;
	for (; pdf_is_dict(ctx, item) && guard < 100000 && depth <= 64; item = pdf_dict_get(ctx, item, PDF_NAME(Next)), guard++)
	{
		n += drop_scripts_in(ctx, item);
		n += drop_outline_scripts(ctx, pdf_dict_get(ctx, item, PDF_NAME(First)), depth + 1);
	}
	return n;
}

/* ---- Text beside what the pages show (fo_pdf_elsewhere_json): every string reachable in the document, told apart by
 * where it is; and the hidden copies written into the pages' content. */

enum { EL_TAG, EL_BOOKMARK, EL_DETAILS, EL_COMMENT, EL_FIELD, EL_LINK, EL_FILE, EL_SCRIPT, EL_OTHER };
static const char *el_names[] = { "tag", "bookmark", "details", "comment", "field", "link", "file", "script", "other" };

typedef struct
{
	pdf_obj *obj;
	int kind, page;
} el_item;

typedef struct
{
	fz_buffer *out;
	int first;
	unsigned char *seen;
	int nseen;
	/* Still to be looked into (kept): a list, not recursion, as bookmarks and tags can be chained by the million. */
	el_item *todo;
	int n, cap;
} el_state;

static void el_text(fz_context *ctx, el_state *e, int kind, int page, const char *text)
{
	const char *s = text;
	while (*s && (unsigned char)*s <= ' ')
		s++;
	if (!*s)
		return;
	fz_append_printf(ctx, e->out, "%s{\"k\":\"%s\",\"p\":%d,\"t\":", e->first ? "" : ",", el_names[kind], page);
	json_str(ctx, e->out, text);
	fz_append_byte(ctx, e->out, '}');
	e->first = 0;
}

static void el_string(fz_context *ctx, el_state *e, int kind, int page, pdf_obj *str)
{
	char *t;
	/* (Longer ones hold data, not words.) */
	if (pdf_to_str_len(ctx, str) == 0 || pdf_to_str_len(ctx, str) > 4 << 20)
		return;
	t = pdf_new_utf8_from_pdf_string_obj(ctx, str);
	fz_try(ctx)
		el_text(ctx, e, kind, page, t);
	fz_always(ctx)
		fz_free(ctx, t);
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* A stream that is text: a script, XMP metadata, a comment's rich text. */
static void el_stream(fz_context *ctx, el_state *e, int kind, int page, pdf_obj *stm)
{
	char *t = NULL;
	fz_var(t);
	fz_try(ctx)
	{
		t = pdf_new_utf8_from_pdf_stream_obj(ctx, stm);
		el_text(ctx, e, kind, page, t);
	}
	fz_always(ctx)
		fz_free(ctx, t);
	fz_catch(ctx)
	{
		/* One that can't be read has nothing to say. */
		fz_rethrow_if(ctx, FZ_ERROR_SYSTEM);
		fz_report_error(ctx);
	}
}

static void el_push(fz_context *ctx, el_state *e, pdf_obj *obj, int kind, int page)
{
	if (!pdf_is_dict(ctx, obj) && !pdf_is_array(ctx, obj))
		return;
	if (pdf_is_indirect(ctx, obj))
	{
		int num = pdf_to_num(ctx, obj);
		if (num <= 0 || num >= e->nseen || e->seen[num])
			return;
		e->seen[num] = 1;
	}
	if (e->n == e->cap)
	{
		int cap = e->cap ? e->cap * 2 : 256;
		e->todo = fz_realloc_array(ctx, e->todo, cap, el_item);
		e->cap = cap;
	}
	e->todo[e->n].obj = pdf_keep_obj(ctx, obj);
	e->todo[e->n].kind = kind;
	e->todo[e->n].page = page;
	e->n++;
}

/* What a dictionary holds, by what it is; else as what it hangs from. */
static int el_kind(fz_context *ctx, pdf_obj *d, int kind)
{
	pdf_obj *type = pdf_dict_get(ctx, d, PDF_NAME(Type)), *sub = pdf_dict_get(ctx, d, PDF_NAME(Subtype));
	if (pdf_name_eq(ctx, sub, PDF_NAME(Widget)) || (kind == EL_COMMENT && pdf_dict_get(ctx, d, PDF_NAME(FT))))
		return EL_FIELD;
	if (kind == EL_COMMENT && pdf_name_eq(ctx, sub, PDF_NAME(Link)))
		return EL_LINK;
	if (pdf_name_eq(ctx, type, PDF_NAME(Filespec)) || pdf_dict_get(ctx, d, PDF_NAME(EF)))
		return EL_FILE;
	if (pdf_dict_get(ctx, d, PDF_NAME(JS)))
		return EL_SCRIPT;
	if (pdf_dict_get(ctx, d, PDF_NAME(URI)))
		return EL_LINK;
	return kind;
}

static void el_look(fz_context *ctx, el_state *e, pdf_obj *obj, int kind, int page)
{
	if (pdf_is_array(ctx, obj))
	{
		for (int i = 0, n = pdf_array_len(ctx, obj); i < n; i++)
		{
			pdf_obj *v = pdf_array_get(ctx, obj, i);
			if (pdf_is_string(ctx, v))
				el_string(ctx, e, kind, page, v);
			else
				el_push(ctx, e, v, kind, page);
		}
		return;
	}
	kind = el_kind(ctx, obj, kind);
	{
		pdf_obj *type = pdf_dict_get(ctx, obj, PDF_NAME(Type));
		int signature = pdf_dict_get(ctx, obj, PDF_NAME(ByteRange)) != NULL;
		/* Fonts have names and codes, not words; a page is looked into by itself. */
		if (pdf_name_eq(ctx, type, PDF_NAME(Font)) || pdf_name_eq(ctx, type, PDF_NAME(Page)))
			return;
		for (int i = 0, n = pdf_dict_len(ctx, obj); i < n; i++)
		{
			const char *key = pdf_to_name(ctx, pdf_dict_get_key(ctx, obj, i));
			pdf_obj *v = pdf_dict_get_val(ctx, obj, i);
			int k = kind;
			if (!strcmp(key, "Metadata") || !strcmp(key, "PieceInfo"))
				k = EL_DETAILS;
			if (!strcmp(key, "AA") || !strcmp(key, "JS"))
				k = EL_SCRIPT;
			if (pdf_is_string(ctx, v))
			{
				/* A signature's own bytes; and checksums. */
				if ((signature && (!strcmp(key, "Contents") || !strcmp(key, "Cert"))) || !strcmp(key, "CheckSum") || !strcmp(key, "ID"))
					continue;
				el_string(ctx, e, k, page, v);
			}
			else if (pdf_is_stream(ctx, v))
			{
				int num = pdf_to_num(ctx, v);
				if ((!strcmp(key, "Metadata") || !strcmp(key, "JS") || !strcmp(key, "RC") || !strcmp(key, "RV") || !strcmp(key, "V")) &&
					num > 0 && num < e->nseen && !e->seen[num])
					el_stream(ctx, e, k, page, v);
				el_push(ctx, e, v, k, page);
			}
			else
				el_push(ctx, e, v, k, page);
		}
	}
}

/* Everything that hangs from obj and wasn't looked into yet. */
static void el_walk(fz_context *ctx, el_state *e, pdf_obj *obj, int kind, int page)
{
	int from = e->n;
	el_push(ctx, e, obj, kind, page);
	while (e->n > from)
	{
		el_item it = e->todo[--e->n];
		fz_try(ctx)
			el_look(ctx, e, it.obj, it.kind, it.page);
		fz_always(ctx)
			pdf_drop_obj(ctx, it.obj);
		fz_catch(ctx)
			fz_rethrow(ctx);
	}
}

typedef struct
{
	pdf_processor super;
	pdf_document *doc;
	el_state *e;
	int page, depth;
} el_proc;

static void el_props(fz_context *ctx, el_proc *p, pdf_obj *props)
{
	static const char *keys[] = { "ActualText", "Alt", "E", "T", "Contents" };
	for (int i = 0; i < (int)nelem(keys); i++)
	{
		pdf_obj *v = pdf_dict_gets(ctx, props, keys[i]);
		if (pdf_is_string(ctx, v))
			el_string(ctx, p->e, EL_TAG, p->page, v);
	}
}

static void el_op_BDC(fz_context *ctx, pdf_processor *proc, const char *tag, pdf_obj *raw, pdf_obj *cooked)
{
	(void)tag;
	(void)raw;
	el_props(ctx, (el_proc *)proc, cooked);
}

static void el_op_Do_form(fz_context *ctx, pdf_processor *proc, const char *name, pdf_obj *form)
{
	el_proc *p = (el_proc *)proc;
	int num = pdf_to_num(ctx, form);
	(void)name;
	/* Each form once. (Marked 2, apart from the walk's 1.) */
	if (p->depth >= 32 || (num > 0 && num < p->e->nseen && (p->e->seen[num] & 2)))
		return;
	if (num > 0 && num < p->e->nseen)
		p->e->seen[num] |= 2;
	p->depth++;
	pdf_process_contents(ctx, proc, p->doc, pdf_xobject_resources(ctx, form), form, NULL, NULL);
	p->depth--;
}

static void el_page_content(fz_context *ctx, el_state *e, pdf_document *doc, pdf_obj *po, int page)
{
	el_proc *p = pdf_new_processor(ctx, sizeof *p);
	p->super.usage = "View";
	p->super.op_BDC = el_op_BDC;
	p->super.op_DP = el_op_BDC;
	p->super.op_Do_form = el_op_Do_form;
	p->doc = doc;
	p->e = e;
	p->page = page;
	fz_try(ctx)
	{
		pdf_process_contents(ctx, &p->super, doc, pdf_dict_get_inheritable(ctx, po, PDF_NAME(Resources)), pdf_dict_get(ctx, po, PDF_NAME(Contents)), NULL, NULL);
		pdf_close_processor(ctx, &p->super);
	}
	fz_always(ctx)
		pdf_drop_processor(ctx, &p->super);
	fz_catch(ctx)
	{
		fz_rethrow_if(ctx, FZ_ERROR_SYSTEM);
		fz_report_error(ctx);
	}
}

char *fo_pdf_elsewhere_json(fo_ctx *c, fo_doc *d)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	el_state e = { 0 };
	char *s = NULL;
	if (!pdf)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return NULL;
	}
	e.first = 1;
	fz_var(s);
	fz_try(CTX)
	{
		pdf_obj *root = pdf_dict_get(CTX, pdf_trailer(CTX, pdf), PDF_NAME(Root));
		pdf_obj *names = pdf_dict_get(CTX, root, PDF_NAME(Names));
		int pages = pdf_count_pages(CTX, pdf);
		e.out = fz_new_buffer(CTX, 4096);
		e.nseen = pdf_xref_len(CTX, pdf);
		e.seen = fz_malloc(CTX, e.nseen);
		memset(e.seen, 0, e.nseen);
		fz_append_byte(CTX, e.out, '[');
		el_walk(CTX, &e, pdf_dict_get(CTX, pdf_trailer(CTX, pdf), PDF_NAME(Info)), EL_DETAILS, -1);
		/* Pages first, so a comment or a field is known by its page. */
		for (int i = 0; i < pages; i++)
		{
			pdf_obj *po = pdf_lookup_page_obj(CTX, pdf, i);
			el_walk(CTX, &e, pdf_dict_get(CTX, po, PDF_NAME(Annots)), EL_COMMENT, i);
			for (int k = 0, n = pdf_dict_len(CTX, po); k < n; k++)
			{
				const char *key = pdf_to_name(CTX, pdf_dict_get_key(CTX, po, k));
				pdf_obj *v = pdf_dict_get_val(CTX, po, k);
				int kind = !strcmp(key, "Metadata") || !strcmp(key, "PieceInfo") ? EL_DETAILS : !strcmp(key, "AA") ? EL_SCRIPT : !strcmp(key, "AF") ? EL_FILE : EL_OTHER;
				if (!strcmp(key, "Parent") || !strcmp(key, "Contents") || !strcmp(key, "Annots") || !strcmp(key, "ID"))
					continue;
				if (!strcmp(key, "Metadata") && pdf_is_stream(CTX, v))
					el_stream(CTX, &e, kind, i, v);
				else if (pdf_is_string(CTX, v))
					el_string(CTX, &e, kind, i, v);
				/* (What the content's tags say comes from the content.) */
				else if (strcmp(key, "Resources"))
					el_walk(CTX, &e, v, kind, i);
			}
			el_page_content(CTX, &e, pdf, po, i);
		}
		el_walk(CTX, &e, pdf_dict_get(CTX, root, PDF_NAME(Outlines)), EL_BOOKMARK, -1);
		el_walk(CTX, &e, pdf_dict_get(CTX, root, PDF_NAME(StructTreeRoot)), EL_TAG, -1);
		el_walk(CTX, &e, pdf_dict_get(CTX, root, PDF_NAME(AcroForm)), EL_FIELD, -1);
		el_walk(CTX, &e, pdf_dict_get(CTX, names, PDF_NAME(EmbeddedFiles)), EL_FILE, -1);
		el_walk(CTX, &e, pdf_dict_get(CTX, root, PDF_NAME(AF)), EL_FILE, -1);
		el_walk(CTX, &e, pdf_dict_get(CTX, names, PDF_NAME(JavaScript)), EL_SCRIPT, -1);
		/* The rest of the catalog; page trees aside. */
		for (int k = 0, n = pdf_dict_len(CTX, root); k < n; k++)
		{
			pdf_obj *key = pdf_dict_get_key(CTX, root, k), *v = pdf_dict_get_val(CTX, root, k);
			if (pdf_name_eq(CTX, key, PDF_NAME(Pages)))
				continue;
			if (pdf_name_eq(CTX, key, PDF_NAME(Metadata)) && pdf_is_stream(CTX, v))
				el_stream(CTX, &e, EL_DETAILS, -1, v);
			else if (pdf_is_string(CTX, v))
				el_string(CTX, &e, EL_OTHER, -1, v);
			else
				el_walk(CTX, &e, v, pdf_name_eq(CTX, key, PDF_NAME(PieceInfo)) ? EL_DETAILS : EL_OTHER, -1);
		}
		fz_append_byte(CTX, e.out, ']');
		s = buffer_to_string(CTX, e.out);
	}
	fz_always(CTX)
	{
		while (e.n > 0)
			pdf_drop_obj(CTX, e.todo[--e.n].obj);
		fz_free(CTX, e.todo);
		fz_free(CTX, e.seen);
		fz_drop_buffer(CTX, e.out);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

/* Takes out of the document, inside the caller's undo step: what & 1 its information and XMP
 * metadata, 2 scripts (document, page, link and field JavaScript), 4 attached files, 8 comments
 * (annotations other than links, form fields and redaction marks), 16 hidden (invisible) text.
 * Returns JSON {"meta","scripts","files","comments","hidden"}: how many of each went. */
char *fo_pdf_sanitize(fo_ctx *c, fo_doc *d, int what)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	fz_buffer *b = NULL;
	char *s = NULL;
	if (!pdf)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return NULL;
	}
	fz_var(b);
	fz_try(CTX)
	{
		pdf_obj *root = pdf_dict_get(CTX, pdf_trailer(CTX, pdf), PDF_NAME(Root));
		pdf_obj *names = pdf_dict_get(CTX, root, PDF_NAME(Names));
		int meta = 0, scripts = 0, files = 0, comments = 0, hidden = 0;
		int pages = pdf_count_pages(CTX, pdf);
		if (what & 1)
		{
			pdf_obj *info = pdf_dict_get(CTX, pdf_trailer(CTX, pdf), PDF_NAME(Info));
			meta += pdf_dict_len(CTX, info);
			if (info)
				pdf_dict_del(CTX, pdf_trailer(CTX, pdf), PDF_NAME(Info));
			if (pdf_dict_get(CTX, root, PDF_NAME(Metadata)))
			{
				pdf_dict_del(CTX, root, PDF_NAME(Metadata));
				meta++;
			}
			for (int i = 0; i < pages; i++)
			{
				pdf_obj *po = pdf_lookup_page_obj(CTX, pdf, i);
				if (pdf_dict_get(CTX, po, PDF_NAME(Metadata)))
				{
					pdf_dict_del(CTX, po, PDF_NAME(Metadata));
					meta++;
				}
				if (pdf_dict_get(CTX, po, PDF_NAME(PieceInfo)))
					pdf_dict_del(CTX, po, PDF_NAME(PieceInfo));
			}
			if (pdf_dict_get(CTX, root, PDF_NAME(PieceInfo)))
				pdf_dict_del(CTX, root, PDF_NAME(PieceInfo));
		}
		if (what & 2)
		{
			pdf_obj *open = pdf_dict_gets(CTX, root, "OpenAction");
			if (pdf_dict_get(CTX, names, PDF_NAME(JavaScript)))
			{
				scripts++;
				pdf_dict_del(CTX, names, PDF_NAME(JavaScript));
			}
			if (pdf_is_dict(CTX, open) && pdf_name_eq(CTX, pdf_dict_get(CTX, open, PDF_NAME(S)), PDF_NAME(JavaScript)))
			{
				pdf_dict_dels(CTX, root, "OpenAction");
				scripts++;
			}
			if (pdf_dict_get(CTX, root, PDF_NAME(AA)))
			{
				pdf_dict_del(CTX, root, PDF_NAME(AA));
				scripts++;
			}
			for (int i = 0; i < pages; i++)
			{
				pdf_obj *po = pdf_lookup_page_obj(CTX, pdf, i), *annots = pdf_dict_get(CTX, po, PDF_NAME(Annots));
				scripts += drop_scripts_in(CTX, po);
				for (int k = 0; k < pdf_array_len(CTX, annots); k++)
					scripts += drop_scripts_in(CTX, pdf_array_get(CTX, annots, k));
			}
			scripts += drop_field_scripts(CTX, pdf_dict_getl(CTX, root, PDF_NAME(AcroForm), PDF_NAME(Fields), NULL), 0);
			scripts += drop_outline_scripts(CTX, pdf_dict_getl(CTX, root, PDF_NAME(Outlines), PDF_NAME(First), NULL), 0);
		}
		if (what & 4)
		{
			pdf_obj *tree = pdf_load_name_tree(CTX, pdf, PDF_NAME(EmbeddedFiles));
			files += pdf_dict_len(CTX, tree);
			pdf_drop_obj(CTX, tree);
			if (pdf_is_dict(CTX, names))
				pdf_dict_del(CTX, names, PDF_NAME(EmbeddedFiles));
			if (pdf_dict_get(CTX, root, PDF_NAME(AF)))
				pdf_dict_del(CTX, root, PDF_NAME(AF));
		}
		for (int i = 0; i < pages && (what & (4 | 8 | 16)); i++)
		{
			pdf_page *page = pdf_load_page(CTX, pdf, i);
			fz_try(CTX)
			{
				pdf_annot *a, *next;
				for (a = pdf_first_annot(CTX, page); a; a = next)
				{
					enum pdf_annot_type t = pdf_annot_type(CTX, a);
					next = pdf_next_annot(CTX, a);
					if ((what & 4) && t == PDF_ANNOT_FILE_ATTACHMENT)
					{
						pdf_delete_annot(CTX, page, a);
						files++;
					}
					else if ((what & 8) && t != PDF_ANNOT_LINK && t != PDF_ANNOT_WIDGET && t != PDF_ANNOT_REDACT && t != PDF_ANNOT_POPUP)
					{
						pdf_delete_annot(CTX, page, a);
						comments++;
					}
				}
				if (what & 16)
				{
					int count = 0;
					pdf_sanitize_filter_options sopts = { 0 };
					pdf_filter_factory filters[2] = { { pdf_new_sanitize_filter, &sopts }, { NULL, NULL } };
					pdf_filter_options fopts = { 0 };
					pdf_obj *saved;
					sopts.opaque = &count;
					sopts.text_filter = drop_invisible_text;
					/* What the tags say of it, too. (The filter runs twice then.) */
					fopts.drop_hidden_copies = 1;
					fopts.recurse = 0;
					fopts.instance_forms = 1;
					fopts.filters = filters;
					saved = stamps_aside(CTX, page);
					fz_try(CTX)
					{
						pdf_filter_page_contents(CTX, pdf, page, &fopts);
						stamps_back(CTX, page, saved);
					}
					fz_always(CTX)
						pdf_drop_obj(CTX, saved);
					fz_catch(CTX)
						fz_rethrow(CTX);
					/* Recognised text is hidden text: it went with the rest, so the page has no layer left. */
					pdf_dict_dels(CTX, page->obj, "PaginautOCRMerged");
					hidden += count / 2;
				}
			}
			fz_always(CTX)
				fz_drop_page(CTX, &page->super);
			fz_catch(CTX)
				fz_rethrow(CTX);
		}
		b = fz_new_buffer(CTX, 96);
		fz_append_printf(CTX, b, "{\"meta\":%d,\"scripts\":%d,\"files\":%d,\"comments\":%d,\"hidden\":%d}", meta, scripts, files, comments, hidden);
		s = buffer_to_string(CTX, b);
	}
	fz_always(CTX)
		fz_drop_buffer(CTX, b);
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

/* Removes the stamps of one kind from a page. Returns how many were there. */
/* After a page's watermarks went: the page lets go of the "Watermark" layer, and when no page uses it any more
 * the layer leaves the document (other readers went on listing an empty "Watermark" layer). */
static void watermark_layer_unused(fz_context *ctx, pdf_document *doc, pdf_obj *pobj)
{
	pdf_obj *root = pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Root));
	pdf_obj *ocp = pdf_dict_get(ctx, root, PDF_NAME(OCProperties));
	pdf_obj *ocgs = pdf_dict_get(ctx, ocp, PDF_NAME(OCGs)), *layer = NULL, *props, *d;
	int n;
	props = pdf_dict_getp(ctx, pobj, "Resources/Properties");
	if (pdf_dict_gets(ctx, props, "PgnWM"))
		pdf_dict_dels(ctx, props, "PgnWM");
	for (int i = 0; i < pdf_array_len(ctx, ocgs); i++)
		if (pdf_dict_gets(ctx, pdf_array_get(ctx, ocgs, i), "PaginautLayer"))
			layer = pdf_array_get(ctx, ocgs, i);
	if (!layer)
		return;
	n = pdf_count_pages(ctx, doc);
	for (int i = 0; i < n; i++)
	{
		pdf_obj *res = pdf_dict_get_inheritable(ctx, pdf_lookup_page_obj(ctx, doc, i), PDF_NAME(Resources));
		if (pdf_dict_getp(ctx, res, "Properties/PgnWM"))
			return;
	}
	for (int i = pdf_array_len(ctx, ocgs) - 1; i >= 0; i--)
		if (!pdf_objcmp(ctx, pdf_array_get(ctx, ocgs, i), layer))
			pdf_array_delete(ctx, ocgs, i);
	d = pdf_dict_get(ctx, ocp, PDF_NAME(D));
	{
		static pdf_obj * const lists[] = { PDF_NAME(Order), PDF_NAME(ON), PDF_NAME(OFF), PDF_NAME(Locked) };
		for (int k = 0; k < (int)nelem(lists); k++)
		{
			pdf_obj *list = pdf_dict_get(ctx, d, lists[k]);
			for (int i = pdf_array_len(ctx, list) - 1; i >= 0; i--)
				if (!pdf_objcmp(ctx, pdf_array_get(ctx, list, i), layer))
					pdf_array_delete(ctx, list, i);
		}
	}
	/* The layers were ours alone: nothing is left to say about them. */
	if (pdf_array_len(ctx, ocgs) == 0)
		pdf_dict_del(ctx, root, PDF_NAME(OCProperties));
}

int fo_stamp_remove(fo_ctx *c, fo_page *p, const char *kind)
{
	pdf_page *page = pdf_page_from_fz_page(CTX, (fz_page *)p);
	int count = 0;
	if (!page)
		return 0;
	fz_try(CTX)
	{
		pdf_obj *contents = pdf_dict_get(CTX, page->obj, PDF_NAME(Contents));
		pdf_obj *xobjs = pdf_dict_getp(CTX, page->obj, "Resources/XObject");
		char prefix[64];
		fz_snprintf(prefix, sizeof prefix, "PgnStamp%s", kind);
		for (int i = pdf_array_len(CTX, contents) - 1; i >= 0; i--)
		{
			pdf_obj *k = pdf_dict_gets(CTX, pdf_array_get(CTX, contents, i), "PaginautStamp");
			if (k && !strcmp(pdf_to_name(CTX, k), kind))
			{
				pdf_array_delete(CTX, contents, i);
				count++;
			}
		}
		for (int i = pdf_dict_len(CTX, xobjs) - 1; count && i >= 0; i--)
			if (!strncmp(pdf_to_name(CTX, pdf_dict_get_key(CTX, xobjs, i)), prefix, strlen(prefix)))
				pdf_dict_del(CTX, xobjs, pdf_dict_get_key(CTX, xobjs, i));
		if (count && !strcmp(kind, "Watermark"))
			watermark_layer_unused(CTX, page->doc, page->obj);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return count;
}

/* ---------------------------------------------------------------- bookmarks, page labels, properties */

/* Takes the document's bookmarks away (fo_pdf_outline_add then builds new ones). */
int fo_pdf_outline_clear(fo_ctx *c, fo_doc *d)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	if (!pdf)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return -1;
	}
	fz_try(CTX)
		pdf_dict_del(CTX, pdf_dict_get(CTX, pdf_trailer(CTX, pdf), PDF_NAME(Root)), PDF_NAME(Outlines));
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}

/* Adds a bookmark as the last child of `parent` (an object number from an
 * earlier call, or 0 for the top level). Returns the new one's object number. */
int fo_pdf_outline_add(fo_ctx *c, fo_doc *d, int parent, const char *title, int page, float y)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	pdf_obj *item = NULL, *outlines = NULL;
	int num = -1;
	if (!pdf)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return -1;
	}
	fz_var(item);
	fz_var(outlines);
	fz_try(CTX)
	{
		pdf_obj *root = pdf_dict_get(CTX, pdf_trailer(CTX, pdf), PDF_NAME(Root));
		pdf_obj *parent_obj;
		if (parent > 0)
			parent_obj = outlines = pdf_new_indirect(CTX, pdf, parent, 0);
		else
		{
			parent_obj = pdf_dict_get(CTX, root, PDF_NAME(Outlines));
			if (!parent_obj)
			{
				outlines = pdf_add_new_dict(CTX, pdf, 4);
				pdf_dict_put(CTX, outlines, PDF_NAME(Type), PDF_NAME(Outlines));
				pdf_dict_put(CTX, root, PDF_NAME(Outlines), outlines);
				parent_obj = outlines;
			}
		}
		if (page >= pdf_count_pages(CTX, pdf))
			page = -1;
		item = outline_add(CTX, pdf, parent_obj, parent <= 0, title, page, y);
		num = pdf_to_num(CTX, item);
	}
	fz_always(CTX)
	{
		pdf_drop_obj(CTX, item);
		pdf_drop_obj(CTX, outlines);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return num;
}

/* The page label ranges: JSON [{"s":first page index,"st":"D"|"r"|"R"|"a"|"A"|"","p":prefix,"n":first number}...]. */
char *fo_pdf_page_label_ranges_json(fo_ctx *c, fo_doc *d)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	pdf_obj *starts = NULL, *dicts = NULL;
	fz_buffer *b = NULL;
	char *s = NULL;
	fz_var(starts);
	fz_var(dicts);
	fz_var(b);
	fz_try(CTX)
	{
		b = fz_new_buffer(CTX, 128);
		fz_append_byte(CTX, b, '[');
		if (pdf)
		{
			pdf_obj *tree = pdf_dict_getp(CTX, pdf_trailer(CTX, pdf), "Root/PageLabels");
			starts = pdf_new_array(CTX, pdf, 8);
			dicts = pdf_new_array(CTX, pdf, 8);
			label_ranges(CTX, tree, starts, dicts, 0);
			for (int i = 0; i < pdf_array_len(CTX, starts); i++)
			{
				pdf_obj *dd = pdf_array_get(CTX, dicts, i);
				pdf_obj *st = pdf_dict_get(CTX, dd, PDF_NAME(St));
				if (i)
					fz_append_byte(CTX, b, ',');
				fz_append_printf(CTX, b, "{\"s\":%d,\"st\":", pdf_array_get_int(CTX, starts, i));
				json_str(CTX, b, pdf_to_name(CTX, pdf_dict_get(CTX, dd, PDF_NAME(S))));
				fz_append_string(CTX, b, ",\"p\":");
				json_str(CTX, b, pdf_dict_get_text_string(CTX, dd, PDF_NAME(P)));
				fz_append_printf(CTX, b, ",\"n\":%d}", st ? pdf_to_int(CTX, st) : 1);
			}
		}
		fz_append_byte(CTX, b, ']');
		s = buffer_to_string(CTX, b);
	}
	fz_always(CTX)
	{
		pdf_drop_obj(CTX, starts);
		pdf_drop_obj(CTX, dicts);
		fz_drop_buffer(CTX, b);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

/* Replaces the page labels with ranges: starting at page index starts[i], style
 * styles[i] ('D', 'r', 'R', 'a', 'A' or 0 for none), prefix, first number.
 * Prefixes are separated by '\n'. count 0 removes the labels. */
int fo_pdf_set_page_labels(fo_ctx *c, fo_doc *d, const int *starts, const char *styles, const char *prefixes, const int *firsts, int count)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	char *copy = NULL;
	if (!pdf)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return -1;
	}
	fz_var(copy);
	fz_try(CTX)
	{
		char *prefix, *next;
		pdf_dict_del(CTX, pdf_dict_get(CTX, pdf_trailer(CTX, pdf), PDF_NAME(Root)), PDF_NAME(PageLabels));
		copy = fz_strdup(CTX, prefixes ? prefixes : "");
		prefix = copy;
		for (int i = 0; i < count; i++)
		{
			next = prefix ? strchr(prefix, '\n') : NULL;
			if (next)
				*next = 0;
			pdf_set_page_labels(CTX, pdf, starts[i], (pdf_page_label_style)(unsigned char)styles[i], prefix && prefix[0] ? prefix : NULL, firsts[i]);
			prefix = next ? next + 1 : NULL;
		}
	}
	fz_always(CTX)
		fz_free(CTX, copy);
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}

/* Sets an entry of the document information ("info:Title", "info:Author"…); empty removes it. */
int fo_set_metadata(fo_ctx *c, fo_doc *d, const char *key, const char *value)
{
	fz_try(CTX)
	{
		pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
		if (pdf && !value[0] && !strncmp(key, "info:", 5))
		{
			pdf_obj *info = pdf_dict_get(CTX, pdf_trailer(CTX, pdf), PDF_NAME(Info));
			if (pdf_is_dict(CTX, info))
				pdf_dict_dels(CTX, info, key + 5);
		}
		else
			fz_set_metadata(CTX, (fz_document *)d, key, value);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}

/* ---------------------------------------------------------------- protect, compress, repair */

/* Collects the pages under `node` that can be read, noting what they inherit
 * (resources, media box, crop box, rotation) from the nodes above. Visited objects
 * are marked (and listed in `seen`, to unmark), which stops at cycles; `bad`
 * counts entries that aren't pages. */
static void collect_pages(fz_context *ctx, pdf_document *doc, pdf_obj *node, pdf_obj *inherit, pdf_obj *out, pdf_obj *seen, int depth, int *bad)
{
	static pdf_obj *const keys[4] = { PDF_NAME(Resources), PDF_NAME(MediaBox), PDF_NAME(CropBox), PDF_NAME(Rotate) };
	pdf_obj *kids = pdf_dict_get(ctx, node, PDF_NAME(Kids));
	pdf_obj *mine = NULL;
	int i, n;
	if (depth > 64 || pdf_mark_obj(ctx, node))
	{
		(*bad)++;
		return;
	}
	pdf_array_push(ctx, seen, node);
	fz_var(mine);
	fz_try(ctx)
	{
		mine = pdf_copy_dict(ctx, inherit);
		for (i = 0; i < 4; i++)
		{
			pdf_obj *v = pdf_dict_get(ctx, node, keys[i]);
			if (v)
				pdf_dict_put(ctx, mine, keys[i], v);
		}
		n = pdf_array_len(ctx, kids);
		for (i = 0; i < n; i++)
		{
			pdf_obj *kid = pdf_array_get(ctx, kids, i);
			if (!pdf_is_dict(ctx, kid))
				(*bad)++;
			else if (pdf_is_array(ctx, pdf_dict_get(ctx, kid, PDF_NAME(Kids))))
				collect_pages(ctx, doc, kid, mine, out, seen, depth + 1, bad);
			else if (pdf_name_eq(ctx, pdf_dict_get(ctx, kid, PDF_NAME(Type)), PDF_NAME(Page)) || pdf_dict_get(ctx, kid, PDF_NAME(Contents)))
			{
				if (pdf_mark_obj(ctx, kid))
				{
					(*bad)++;
					continue;
				}
				pdf_array_push(ctx, seen, kid);
				for (int k = 0; k < 4; k++)
					if (!pdf_dict_get(ctx, kid, keys[k]) && pdf_dict_get(ctx, mine, keys[k]))
						pdf_dict_put(ctx, kid, keys[k], pdf_dict_get(ctx, mine, keys[k]));
				pdf_array_push(ctx, out, kid);
			}
			else
				(*bad)++;
		}
	}
	fz_always(ctx)
		pdf_drop_obj(ctx, mine);
	fz_catch(ctx)
		fz_rethrow(ctx);
}

int fo_pdf_fix_page_tree(fo_ctx *c, fo_doc *d)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	pdf_obj *pages = NULL, *seen = NULL, *inherit = NULL;
	int bad = 0, dropped = 0;
	if (!pdf || !pdf_was_repaired(CTX, pdf))
		return 0;
	fz_var(pages);
	fz_var(seen);
	fz_var(inherit);
	fz_try(CTX)
	{
		pdf_obj *root = pdf_dict_getp(CTX, pdf_trailer(CTX, pdf), "Root/Pages");
		int count = pdf_dict_get_int(CTX, root, PDF_NAME(Count));
		pages = pdf_new_array(CTX, pdf, 64);
		seen = pdf_new_array(CTX, pdf, 64);
		inherit = pdf_new_dict(CTX, pdf, 4);
		collect_pages(CTX, pdf, root, inherit, pages, seen, 0, &bad);
		if ((bad || pdf_array_len(CTX, pages) != count) && pdf_array_len(CTX, pages) > 0)
		{
			/* One flat list of the pages that can be read, each with what it inherited. */
			int n = pdf_array_len(CTX, pages);
			pdf_begin_operation(CTX, pdf, "Repair page tree");
			fz_try(CTX)
			{
				for (int i = 0; i < n; i++)
					pdf_dict_put(CTX, pdf_array_get(CTX, pages, i), PDF_NAME(Parent), root);
				pdf_dict_put(CTX, root, PDF_NAME(Kids), pages);
				pdf_dict_put_int(CTX, root, PDF_NAME(Count), n);
				pdf_dict_del(CTX, root, PDF_NAME(Parent));
			}
			fz_always(CTX)
				pdf_end_operation(CTX, pdf);
			fz_catch(CTX)
				fz_rethrow(CTX);
			dropped = count > n ? count - n : 0;
		}
	}
	fz_always(CTX)
	{
		for (int i = 0; i < pdf_array_len(CTX, seen); i++)
			pdf_unmark_obj(CTX, pdf_array_get(CTX, seen, i));
		pdf_drop_obj(CTX, pages);
		pdf_drop_obj(CTX, seen);
		pdf_drop_obj(CTX, inherit);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return dropped;
}

char *fo_pdf_security_json(fo_ctx *c, fo_doc *d, const char *password)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	fz_buffer *b = NULL;
	char *s = NULL;
	fz_var(b);
	fz_try(CTX)
	{
		int owner = 1, opens = 0, perms = -1, bits = 0;
		const char *method = "";
		if (pdf && pdf->crypt)
		{
			/* pdf_needs_password tries the empty password, which drops the keys when
			 * that's wrong; authenticating again with the one it was opened with (or
			 * none) puts them back, and says whether that one is the owner's. */
			opens = pdf_needs_password(CTX, pdf);
			owner = (pdf_authenticate_password(CTX, pdf, password ? password : "") & 4) != 0;
			perms = pdf_crypt_permissions(CTX, pdf->crypt);
			method = pdf_crypt_method(CTX, pdf->crypt);
			bits = pdf_crypt_length(CTX, pdf->crypt);
		}
		b = fz_new_buffer(CTX, 128);
		fz_append_string(CTX, b, "{\"method\":");
		json_str(CTX, b, method);
		fz_append_printf(CTX, b, ",\"bits\":%d,\"perms\":%d,\"owner\":%s,\"opens\":%s,\"repaired\":%s}", bits, perms,
			owner ? "true" : "false", opens ? "true" : "false", pdf && pdf_was_repaired(CTX, pdf) ? "true" : "false");
		s = buffer_to_string(CTX, b);
	}
	fz_always(CTX)
		fz_drop_buffer(CTX, b);
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

int fo_pdf_check_owner(fo_ctx *c, fo_doc *d, const char *candidate, const char *current)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	int ok = 0;
	if (!pdf || !pdf->crypt)
		return 1;
	fz_try(CTX)
	{
		ok = (pdf_authenticate_password(CTX, pdf, candidate) & 4) != 0;
		/* A wrong one leaves the document without its keys: authenticate it again. */
		if (!ok)
			pdf_authenticate_password(CTX, pdf, current ? current : "");
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return ok;
}

int fo_pdf_rewrite_images(fo_ctx *c, fo_doc *d, int dpi, int quality, int lossless_too)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	pdf_image_rewriter_options o;
	char q[8];
	if (!pdf)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return -1;
	}
	memset(&o, 0, sizeof o);
	snprintf(q, sizeof q, "%d", quality);
	/* Pictures shown finer than 1.5x the target are brought down to it; photos
	 * (and, for the smallest size, lossless pictures too) are saved as JPEG. */
	o.color_lossy_image_subsample_method = o.gray_lossy_image_subsample_method = FZ_SUBSAMPLE_BICUBIC;
	o.color_lossless_image_subsample_method = o.gray_lossless_image_subsample_method = FZ_SUBSAMPLE_BICUBIC;
	o.color_lossy_image_subsample_threshold = o.gray_lossy_image_subsample_threshold = dpi * 3 / 2;
	o.color_lossy_image_subsample_to = o.gray_lossy_image_subsample_to = dpi;
	o.color_lossless_image_subsample_threshold = o.gray_lossless_image_subsample_threshold = dpi * 3 / 2;
	o.color_lossless_image_subsample_to = o.gray_lossless_image_subsample_to = dpi;
	o.color_lossy_image_recompress_method = o.gray_lossy_image_recompress_method = FZ_RECOMPRESS_JPEG;
	o.color_lossy_image_recompress_quality = o.gray_lossy_image_recompress_quality = q;
	o.color_lossless_image_recompress_method = o.gray_lossless_image_recompress_method = lossless_too ? FZ_RECOMPRESS_JPEG : FZ_RECOMPRESS_SAME;
	o.color_lossless_image_recompress_quality = o.gray_lossless_image_recompress_quality = lossless_too ? q : NULL;
	/* Black-and-white scans stay sharp: only very fine ones are brought down, to twice the target. */
	o.bitonal_image_subsample_method = FZ_SUBSAMPLE_AVERAGE;
	o.bitonal_image_subsample_threshold = dpi * 3;
	o.bitonal_image_subsample_to = dpi * 2;
	o.bitonal_image_recompress_method = FZ_RECOMPRESS_SAME;
	o.recompress_when = FZ_RECOMPRESS_WHEN_SMALLER;
	pdf_begin_operation(CTX, pdf, "Compress pictures");
	fz_try(CTX)
		pdf_rewrite_images(CTX, pdf, &o);
	fz_always(CTX)
		pdf_end_operation(CTX, pdf);
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}

int fo_pdf_save_with(fo_ctx *c, fo_doc *d, const char *path, int encrypt, int permissions, const char *owner, const char *user, int compact)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	pdf_write_options opts = pdf_default_write_options;
	if (!pdf)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return -1;
	}
	opts.do_compress = 1;
	opts.do_compress_images = 1;
	opts.do_compress_fonts = 1;
	opts.do_garbage = compact ? 3 : 1;
	if (compact)
	{
		opts.do_use_objstms = 1;
		opts.compression_effort = 100;
	}
	if (encrypt == 0)
		opts.do_encrypt = PDF_ENCRYPT_NONE;
	else if (encrypt == 1)
	{
		opts.do_encrypt = PDF_ENCRYPT_AES_256;
		opts.permissions = permissions;
		fz_strlcpy(opts.opwd_utf8, owner ? owner : "", sizeof opts.opwd_utf8);
		fz_strlcpy(opts.upwd_utf8, user ? user : "", sizeof opts.upwd_utf8);
	}
	fz_try(CTX)
	{
		char *p = os_path(CTX, path);
		fz_try(CTX)
		{
			if (fd_path(p) >= 0)
			{
				fz_output *out = open_output_at(CTX, p, 0);
				fz_try(CTX)
				{
					pdf_write_document(CTX, pdf, out, &opts);
					fz_close_output(CTX, out);
				}
				fz_always(CTX)
					fz_drop_output(CTX, out);
				fz_catch(CTX)
					fz_rethrow(CTX);
			}
			else
				pdf_save_document(CTX, pdf, p, &opts);
		}
		fz_always(CTX)
			fz_free(CTX, p);
		fz_catch(CTX)
			fz_rethrow(CTX);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}

/* ---------------------------------------------------------------- pictures */

static fz_stext_page *pictures_of(fz_context *ctx, fz_display_list *l)
{
	fz_stext_options opts;
	fz_init_stext_options(ctx, &opts);
	opts.flags |= FZ_STEXT_PRESERVE_IMAGES;
	return fz_new_stext_page_from_display_list(ctx, l, &opts);
}

static fz_stext_block *nth_picture(fz_context *ctx, fz_stext_page *t, int idx)
{
	for (fz_stext_block *b = t->first_block; b; b = b->next)
		if (b->type == FZ_STEXT_BLOCK_IMAGE && b->u.i.image && idx-- == 0)
			return b;
	fz_throw(ctx, FZ_ERROR_ARGUMENT, "no such picture");
}

/* The picture's own bytes, when they can be saved as they are (a JPEG or JPEG 2000 file). */
static fz_buffer *original_bytes(fz_context *ctx, fz_image *img, const char **ext)
{
	fz_compressed_buffer *cb = fz_compressed_image_buffer(ctx, img);
	if (!cb || !cb->buffer)
		return NULL;
	if (cb->params.type == FZ_IMAGE_JPEG)
		*ext = "jpg";
	else if (cb->params.type == FZ_IMAGE_JPX)
		*ext = "jp2";
	else
		return NULL;
	return fz_keep_buffer(ctx, cb->buffer);
}

/* The picture as PNG: full resolution, RGB or gray, with its transparency. */
static fz_buffer *picture_png(fz_context *ctx, fz_image *img)
{
	fz_pixmap *pix = NULL, *rgb = NULL, *mask = NULL, *scaled = NULL, *both = NULL;
	fz_buffer *out = NULL;
	fz_var(pix);
	fz_var(rgb);
	fz_var(mask);
	fz_var(scaled);
	fz_var(both);
	fz_try(ctx)
	{
		fz_pixmap *use;
		pix = fz_get_pixmap_from_image(ctx, img, NULL, NULL, NULL, NULL);
		use = pix;
		if (pix->colorspace && !fz_colorspace_is_gray(ctx, pix->colorspace) && !fz_colorspace_is_rgb(ctx, pix->colorspace))
			use = rgb = fz_convert_pixmap(ctx, pix, fz_device_rgb(ctx), NULL, NULL, fz_default_color_params, 1);
		if (img->mask && !use->alpha)
		{
			mask = fz_get_pixmap_from_image(ctx, img->mask, NULL, NULL, NULL, NULL);
			if (mask->n == 1 && !mask->alpha)
			{
				if (mask->w != use->w || mask->h != use->h)
				{
					fz_irect clip = { 0, 0, use->w, use->h };
					scaled = fz_scale_pixmap(ctx, mask, 0, 0, use->w, use->h, &clip);
				}
				both = fz_new_pixmap_from_color_and_mask(ctx, use, scaled ? scaled : mask);
				use = both;
			}
		}
		out = fz_new_buffer_from_pixmap_as_png(ctx, use, fz_default_color_params);
	}
	fz_always(ctx)
	{
		fz_drop_pixmap(ctx, pix);
		fz_drop_pixmap(ctx, rgb);
		fz_drop_pixmap(ctx, mask);
		fz_drop_pixmap(ctx, scaled);
		fz_drop_pixmap(ctx, both);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
	return out;
}

/* A one-page PDF with just the picture, stored as it is, at the size it has on the page. */
static fz_buffer *picture_pdf(fz_context *ctx, fz_image *img, fz_rect r)
{
	pdf_document *doc = NULL;
	pdf_obj *res = NULL, *page = NULL;
	fz_buffer *contents = NULL, *out = NULL;
	fz_output *o = NULL;
	fz_var(doc);
	fz_var(res);
	fz_var(page);
	fz_var(contents);
	fz_var(out);
	fz_var(o);
	fz_try(ctx)
	{
		float w = fz_max(1, r.x1 - r.x0), h = fz_max(1, r.y1 - r.y0);
		pdf_write_options opts = pdf_default_write_options;
		doc = pdf_create_document(ctx);
		res = pdf_new_dict(ctx, doc, 1);
		pdf_dict_putp_drop(ctx, res, "XObject/Im0", pdf_add_image(ctx, doc, img));
		contents = fz_new_buffer(ctx, 64);
		fz_append_printf(ctx, contents, "q %g 0 0 %g 0 0 cm /Im0 Do Q", w, h);
		page = pdf_add_page(ctx, doc, fz_make_rect(0, 0, w, h), 0, res, contents);
		pdf_insert_page(ctx, doc, -1, page);
		out = fz_new_buffer(ctx, 1024);
		o = fz_new_output_with_buffer(ctx, out);
		opts.do_compress = 1;
		opts.do_garbage = 1;
		pdf_write_document(ctx, doc, o, &opts);
		fz_close_output(ctx, o);
	}
	fz_always(ctx)
	{
		fz_drop_output(ctx, o);
		fz_drop_buffer(ctx, contents);
		pdf_drop_obj(ctx, page);
		pdf_drop_obj(ctx, res);
		pdf_drop_document(ctx, doc);
	}
	fz_catch(ctx)
	{
		fz_drop_buffer(ctx, out);
		fz_rethrow(ctx);
	}
	return out;
}

char *fo_pictures_json(fo_ctx *c, fo_list *l, const float b[4])
{
	fz_stext_page *t = NULL;
	fz_buffer *buf = NULL;
	char *s = NULL;
	fz_var(t);
	fz_var(buf);
	fz_try(CTX)
	{
		int first = 1;
		t = pictures_of(CTX, (fz_display_list *)l);
		buf = fz_new_buffer(CTX, 256);
		fz_append_byte(CTX, buf, '[');
		for (fz_stext_block *block = t->first_block; block; block = block->next)
		{
			fz_image *img;
			fz_compressed_buffer *cb;
			const char *ext = "png";
			unsigned char md5[16];
			if (block->type != FZ_STEXT_BLOCK_IMAGE || !block->u.i.image)
				continue;
			img = block->u.i.image;
			cb = fz_compressed_image_buffer(CTX, img);
			if (cb && cb->params.type == FZ_IMAGE_JPEG)
				ext = "jpg";
			else if (cb && cb->params.type == FZ_IMAGE_JPX)
				ext = "jp2";
			if (!first)
				fz_append_byte(CTX, buf, ',');
			first = 0;
			json_printf(CTX, buf, "{\"r\":[%g,%g,%g,%g],\"w\":%d,\"h\":%d,\"k\":\"%s\",\"m\":%d,\"n\":%zu,\"id\":\"",
				block->bbox.x0 - b[0], block->bbox.y0 - b[1], block->bbox.x1 - b[0], block->bbox.y1 - b[1],
				img->w, img->h, ext, img->mask || img->imagemask ? 1 : 0, cb && cb->buffer ? cb->buffer->len : 0);
			/* The same picture used again (on other pages, too) has the same id. */
			if (cb && cb->buffer)
			{
				fz_md5_buffer(CTX, cb->buffer, md5);
				for (int i = 0; i < 16; i++)
					fz_append_printf(CTX, buf, "%02x", md5[i]);
			}
			fz_append_string(CTX, buf, "\"}");
		}
		fz_append_byte(CTX, buf, ']');
		s = buffer_to_string(CTX, buf);
	}
	fz_always(CTX)
	{
		fz_drop_stext_page(CTX, t);
		fz_drop_buffer(CTX, buf);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

int fo_picture_data(fo_ctx *c, fo_list *l, int idx, int fmt, unsigned char **data, size_t *len, char ext[8])
{
	fz_stext_page *t = NULL;
	fz_buffer *out = NULL;
	*data = NULL;
	*len = 0;
	fz_var(t);
	fz_var(out);
	fz_try(CTX)
	{
		fz_stext_block *block;
		const char *e = "png";
		t = pictures_of(CTX, (fz_display_list *)l);
		block = nth_picture(CTX, t, idx);
		if (fmt == 0)
			out = original_bytes(CTX, block->u.i.image, &e);
		if (fmt == 2)
		{
			out = picture_pdf(CTX, block->u.i.image, block->bbox);
			e = "pdf";
		}
		if (!out)
		{
			out = picture_png(CTX, block->u.i.image);
			e = "png";
		}
		fz_strlcpy(ext, e, 8);
		*len = out->len;
		*data = fz_malloc(CTX, out->len ? out->len : 1);
		memcpy(*data, out->data, out->len);
	}
	fz_always(CTX)
	{
		fz_drop_stext_page(CTX, t);
		fz_drop_buffer(CTX, out);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}

/* ---------------------------------------------------------------- attachments */

/* Every embedded file: the document's (EmbeddedFiles), then those pinned to pages
 * (FileAttachment annotations), each once. `pages` gets the page index, or -1. */
static void collect_attachments(fz_context *ctx, pdf_document *doc, pdf_obj *files, pdf_obj *pages)
{
	pdf_obj *tree = pdf_load_name_tree(ctx, doc, PDF_NAME(EmbeddedFiles));
	fz_try(ctx)
	{
		int n = pdf_dict_len(ctx, tree);
		for (int i = 0; i < n; i++)
		{
			pdf_obj *fs = pdf_dict_get_val(ctx, tree, i);
			if (pdf_is_embedded_file(ctx, fs))
			{
				pdf_array_push(ctx, files, fs);
				pdf_array_push_int(ctx, pages, -1);
			}
		}
		n = pdf_count_pages(ctx, doc);
		for (int p = 0; p < n; p++)
		{
			pdf_obj *annots = pdf_dict_get(ctx, pdf_lookup_page_obj(ctx, doc, p), PDF_NAME(Annots));
			for (int a = 0; a < pdf_array_len(ctx, annots); a++)
			{
				pdf_obj *annot = pdf_array_get(ctx, annots, a);
				pdf_obj *fs = pdf_dict_get(ctx, annot, PDF_NAME(FS));
				int dup = 0;
				if (!pdf_name_eq(ctx, pdf_dict_get(ctx, annot, PDF_NAME(Subtype)), PDF_NAME(FileAttachment)) || !pdf_is_embedded_file(ctx, fs))
					continue;
				for (int k = 0; k < pdf_array_len(ctx, files) && !dup; k++)
					dup = pdf_is_indirect(ctx, fs) && pdf_to_num(ctx, fs) == pdf_to_num(ctx, pdf_array_get(ctx, files, k));
				if (dup)
					continue;
				pdf_array_push(ctx, files, fs);
				pdf_array_push_int(ctx, pages, p);
			}
		}
	}
	fz_always(ctx)
		pdf_drop_obj(ctx, tree);
	fz_catch(ctx)
		fz_rethrow(ctx);
}

char *fo_attachments_json(fo_ctx *c, fo_doc *d)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	pdf_obj *files = NULL, *pages = NULL;
	fz_buffer *b = NULL;
	char *s = NULL;
	fz_var(files);
	fz_var(pages);
	fz_var(b);
	fz_try(CTX)
	{
		b = fz_new_buffer(CTX, 256);
		fz_append_byte(CTX, b, '[');
		if (pdf)
		{
			files = pdf_new_array(CTX, pdf, 8);
			pages = pdf_new_array(CTX, pdf, 8);
			collect_attachments(CTX, pdf, files, pages);
			for (int i = 0; i < pdf_array_len(CTX, files); i++)
			{
				pdf_obj *fs = pdf_array_get(CTX, files, i);
				pdf_filespec_params prm;
				pdf_get_filespec_params(CTX, fs, &prm);
				if (i)
					fz_append_byte(CTX, b, ',');
				char when[32];
				/* fz_append_printf has no %lld. */
				snprintf(when, sizeof when, "%lld", (long long)prm.modified);
				fz_append_printf(CTX, b, "{\"i\":%d,\"page\":%d,\"size\":%d,\"modified\":%s,\"name\":", i, pdf_array_get_int(CTX, pages, i), prm.size, when);
				json_str(CTX, b, prm.filename ? prm.filename : "");
				fz_append_string(CTX, b, ",\"mime\":");
				json_str(CTX, b, prm.mimetype ? prm.mimetype : "");
				fz_append_string(CTX, b, ",\"desc\":");
				json_str(CTX, b, pdf_dict_get_text_string(CTX, fs, PDF_NAME(Desc)));
				fz_append_byte(CTX, b, '}');
			}
		}
		fz_append_byte(CTX, b, ']');
		s = buffer_to_string(CTX, b);
	}
	fz_always(CTX)
	{
		pdf_drop_obj(CTX, files);
		pdf_drop_obj(CTX, pages);
		fz_drop_buffer(CTX, b);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

int fo_attachment_data(fo_ctx *c, fo_doc *d, int idx, unsigned char **data, size_t *len)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	pdf_obj *files = NULL, *pages = NULL;
	fz_buffer *buf = NULL;
	*data = NULL;
	*len = 0;
	fz_var(files);
	fz_var(pages);
	fz_var(buf);
	fz_try(CTX)
	{
		if (!pdf)
			fz_throw(CTX, FZ_ERROR_ARGUMENT, "not a PDF");
		files = pdf_new_array(CTX, pdf, 8);
		pages = pdf_new_array(CTX, pdf, 8);
		collect_attachments(CTX, pdf, files, pages);
		if (idx < 0 || idx >= pdf_array_len(CTX, files))
			fz_throw(CTX, FZ_ERROR_ARGUMENT, "no such attachment");
		buf = pdf_load_embedded_file_contents(CTX, pdf_array_get(CTX, files, idx));
		if (!buf)
			fz_throw(CTX, FZ_ERROR_FORMAT, "the attachment is empty or can't be read");
		*len = buf->len;
		*data = fz_malloc(CTX, buf->len ? buf->len : 1);
		memcpy(*data, buf->data, buf->len);
	}
	fz_always(CTX)
	{
		pdf_drop_obj(CTX, files);
		pdf_drop_obj(CTX, pages);
		fz_drop_buffer(CTX, buf);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}

/* Writes the EmbeddedFiles name tree again as one flat, sorted list from `tree` (name → file). */
static void write_embedded_files(fz_context *ctx, pdf_document *doc, pdf_obj *tree)
{
	pdf_obj *root = pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Root));
	pdf_obj *names = pdf_dict_get(ctx, root, PDF_NAME(Names)), *ef, *arr;
	int n = pdf_dict_len(ctx, tree);
	if (!n)
	{
		if (pdf_is_dict(ctx, names))
			pdf_dict_del(ctx, names, PDF_NAME(EmbeddedFiles));
		return;
	}
	if (!names)
		names = pdf_dict_put_dict(ctx, root, PDF_NAME(Names), 1);
	ef = pdf_dict_put_dict(ctx, names, PDF_NAME(EmbeddedFiles), 1);
	arr = pdf_dict_put_array(ctx, ef, PDF_NAME(Names), 2 * n);
	pdf_sort_dict(ctx, tree);
	for (int i = 0; i < n; i++)
	{
		pdf_array_push_text_string(ctx, arr, pdf_to_name(ctx, pdf_dict_get_key(ctx, tree, i)));
		pdf_array_push(ctx, arr, pdf_dict_get_val(ctx, tree, i));
	}
}

int fo_pdf_attachment_add(fo_ctx *c, fo_doc *d, const char *name, const char *mime, const unsigned char *data, size_t len, long long modified)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	pdf_obj *tree = NULL, *fs = NULL;
	fz_buffer *buf = NULL;
	int began = 0;
	if (!pdf)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return -1;
	}
	fz_var(tree);
	fz_var(fs);
	fz_var(buf);
	fz_var(began);
	fz_try(CTX)
	{
		char key[512], base[480];
		int k = 2;
		size_t cut;
		pdf_begin_operation(CTX, pdf, "Attach file");
		began = 1;
		buf = fz_new_buffer_from_copied_data(CTX, data, len);
		fs = pdf_add_embedded_file(CTX, pdf, name, mime && mime[0] ? mime : NULL, buf, modified, modified, 1);
		tree = pdf_load_name_tree(CTX, pdf, PDF_NAME(EmbeddedFiles));
		/* None yet: MuPDF gives no tree at all. */
		if (!tree)
			tree = pdf_new_dict(CTX, pdf, 1);
		/* A name already used gets a number, as Explorer does. */
		/* The name the numbers are added to is cut short enough that they always fit (at a whole letter): a
		 * very long name with its number used to be cut back to the same name, and the search never ended. */
		fz_strlcpy(base, name, sizeof base);
		cut = strlen(base);
		if (strlen(name) > cut)
			while (cut > 0 && ((unsigned char)name[cut] & 0xC0) == 0x80)
				cut--;
		base[cut] = 0;
		fz_strlcpy(key, strlen(name) < sizeof key ? name : base, sizeof key);
		while (pdf_dict_gets(CTX, tree, key))
			fz_snprintf(key, sizeof key, "%s (%d)", base, k++);
		pdf_dict_puts(CTX, tree, key, fs);
		write_embedded_files(CTX, pdf, tree);
		pdf_end_operation(CTX, pdf);
		began = 0;
	}
	fz_always(CTX)
	{
		pdf_drop_obj(CTX, tree);
		pdf_drop_obj(CTX, fs);
		fz_drop_buffer(CTX, buf);
	}
	fz_catch(CTX)
	{
		if (began)
			abandon_step(CTX, pdf);
		FAIL();
		return -1;
	}
	return 0;
}

int fo_pdf_attachment_remove(fo_ctx *c, fo_doc *d, int idx)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	pdf_obj *files = NULL, *pages = NULL, *tree = NULL;
	int began = 0;
	if (!pdf)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return -1;
	}
	fz_var(files);
	fz_var(pages);
	fz_var(tree);
	fz_var(began);
	fz_try(CTX)
	{
		pdf_obj *fs;
		int page;
		files = pdf_new_array(CTX, pdf, 8);
		pages = pdf_new_array(CTX, pdf, 8);
		collect_attachments(CTX, pdf, files, pages);
		if (idx < 0 || idx >= pdf_array_len(CTX, files))
			fz_throw(CTX, FZ_ERROR_ARGUMENT, "no such attachment");
		fs = pdf_array_get(CTX, files, idx);
		page = pdf_array_get_int(CTX, pages, idx);
		pdf_begin_operation(CTX, pdf, "Remove attachment");
		began = 1;
		if (page < 0)
		{
			/* Off the document's list (every entry that is this file). */
			pdf_obj *keep = NULL;
			tree = pdf_load_name_tree(CTX, pdf, PDF_NAME(EmbeddedFiles));
			fz_var(keep);
			fz_try(CTX)
			{
				keep = pdf_new_dict(CTX, pdf, pdf_dict_len(CTX, tree));
				for (int i = 0; i < pdf_dict_len(CTX, tree); i++)
				{
					pdf_obj *v = pdf_dict_get_val(CTX, tree, i);
					if (!(v == fs || (pdf_is_indirect(CTX, v) && pdf_to_num(CTX, v) == pdf_to_num(CTX, fs))))
						pdf_dict_put(CTX, keep, pdf_dict_get_key(CTX, tree, i), v);
				}
				write_embedded_files(CTX, pdf, keep);
			}
			fz_always(CTX)
				pdf_drop_obj(CTX, keep);
			fz_catch(CTX)
				fz_rethrow(CTX);
		}
		else
		{
			/* The pin(s) on its page go (through the page, which may be open and showing them). */
			pdf_page *pg = pdf_load_page(CTX, pdf, page);
			fz_try(CTX)
			{
				pdf_annot *a = pdf_first_annot(CTX, pg), *next;
				for (; a; a = next)
				{
					pdf_obj *o = pdf_annot_obj(CTX, a), *afs = pdf_dict_get(CTX, o, PDF_NAME(FS));
					next = pdf_next_annot(CTX, a);
					if (pdf_name_eq(CTX, pdf_dict_get(CTX, o, PDF_NAME(Subtype)), PDF_NAME(FileAttachment)) &&
						(afs == fs || (pdf_is_indirect(CTX, afs) && pdf_to_num(CTX, afs) == pdf_to_num(CTX, fs))))
						pdf_delete_annot(CTX, pg, a);
				}
			}
			fz_always(CTX)
				fz_drop_page(CTX, &pg->super);
			fz_catch(CTX)
				fz_rethrow(CTX);
		}
		pdf_end_operation(CTX, pdf);
		began = 0;
	}
	fz_always(CTX)
	{
		pdf_drop_obj(CTX, files);
		pdf_drop_obj(CTX, pages);
		pdf_drop_obj(CTX, tree);
	}
	fz_catch(CTX)
	{
		if (began)
			abandon_step(CTX, pdf);
		FAIL();
		return -1;
	}
	return 0;
}

/* ---------------------------------------------------------------- areas */

static int take_buffer(fz_context *ctx, fz_buffer *buf, unsigned char **data, size_t *len)
{
	*len = buf->len;
	*data = fz_malloc(ctx, buf->len ? buf->len : 1);
	memcpy(*data, buf->data, buf->len);
	return 0;
}

/* kind: 0 PNG, 1 SVG, 2 JPEG, 3 PNM (plain RGB, for writers of other formats). */
int fo_area_image(fo_ctx *c, fo_list *l, const float b[4], const float area[4], int rot, float dpi, int kind, unsigned char **data, size_t *len)
{
	fz_pixmap *pix = NULL;
	fz_device *dev = NULL;
	fz_buffer *buf = NULL;
	fz_output *out = NULL;
	*data = NULL;
	*len = 0;
	fz_var(pix);
	fz_var(dev);
	fz_var(buf);
	fz_var(out);
	fz_try(CTX)
	{
		fz_rect r = fz_make_rect(area[0] + b[0], area[1] + b[1], area[2] + b[0], area[3] + b[1]);
		/* Turned as the page is shown, with the area's corner at 0,0. */
		fz_matrix turn = fz_rotate((float)rot);
		fz_rect t = fz_transform_rect(r, turn);
		turn = fz_concat(turn, fz_translate(-t.x0, -t.y0));
		if (kind == 1)
		{
			/* Vector: text as outlines, so it looks the same everywhere. */
			buf = fz_new_buffer(CTX, 4096);
			out = fz_new_output_with_buffer(CTX, buf);
			dev = fz_new_svg_device(CTX, out, t.x1 - t.x0, t.y1 - t.y0, FZ_SVG_TEXT_AS_PATH, 1);
			fz_run_display_list(CTX, (fz_display_list *)l, dev, turn, fz_make_rect(0, 0, t.x1 - t.x0, t.y1 - t.y0), NULL);
			fz_close_device(CTX, dev);
			fz_close_output(CTX, out);
		}
		else
		{
			float z = dpi / 72;
			fz_matrix ctm = fz_concat(turn, fz_scale(z, z));
			fz_irect box = fz_round_rect(fz_transform_rect(r, ctm));
			if ((int64_t)(box.x1 - box.x0) * (box.y1 - box.y0) > 200000000)
				fz_throw(CTX, FZ_ERROR_LIMIT, "that's too large at this resolution; choose a lower one");
			pix = fz_new_pixmap_with_bbox(CTX, fz_device_rgb(CTX), box, NULL, 0);
			fz_clear_pixmap_with_value(CTX, pix, 255);
			dev = fz_new_draw_device(CTX, fz_identity, pix);
			fz_run_display_list(CTX, (fz_display_list *)l, dev, ctm, fz_rect_from_irect(box), NULL);
			fz_close_device(CTX, dev);
			pix->xres = pix->yres = (int)dpi;
			if (kind == 2)
				buf = fz_new_buffer_from_pixmap_as_jpeg(CTX, pix, fz_default_color_params, 90, 0);
			else if (kind == 3)
				buf = fz_new_buffer_from_pixmap_as_pnm(CTX, pix, fz_default_color_params);
			else
				buf = fz_new_buffer_from_pixmap_as_png(CTX, pix, fz_default_color_params);
		}
		take_buffer(CTX, buf, data, len);
	}
	fz_always(CTX)
	{
		fz_drop_device(CTX, dev);
		fz_drop_output(CTX, out);
		fz_drop_pixmap(CTX, pix);
		fz_drop_buffer(CTX, buf);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}

char *fo_area_text(fo_ctx *c, fo_list *l, const float b[4], const float area[4])
{
	fz_stext_page *t = NULL;
	char *s = NULL, *copy = NULL;
	fz_var(t);
	fz_var(copy);
	fz_try(CTX)
	{
		fz_stext_options opts;
		fz_init_stext_options(CTX, &opts);
		opts.flags |= FZ_STEXT_DEHYPHENATE;
		t = fz_new_stext_page_from_display_list(CTX, (fz_display_list *)l, &opts);
		copy = fz_copy_rectangle(CTX, t, fz_make_rect(area[0] + b[0], area[1] + b[1], area[2] + b[0], area[3] + b[1]), 1);
		s = fz_strdup(CTX, copy ? copy : "");
	}
	fz_always(CTX)
	{
		fz_free(CTX, copy);
		fz_drop_stext_page(CTX, t);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

/* The text in each of n areas (4 floats each, relative to the page origin), as a JSON array of strings: the page's
 * text is read once for all of them. */
char *fo_area_texts_json(fo_ctx *c, fo_list *l, const float b[4], const float *areas, int n)
{
	fz_stext_page *t = NULL;
	fz_buffer *buf = NULL;
	char *copy = NULL, *s = NULL;
	fz_var(t);
	fz_var(buf);
	fz_var(copy);
	fz_try(CTX)
	{
		fz_stext_options opts;
		fz_init_stext_options(CTX, &opts);
		opts.flags |= FZ_STEXT_DEHYPHENATE;
		t = fz_new_stext_page_from_display_list(CTX, (fz_display_list *)l, &opts);
		buf = fz_new_buffer(CTX, 64 + n * 24);
		fz_append_byte(CTX, buf, '[');
		for (int i = 0; i < n; i++)
		{
			const float *a = areas + 4 * i;
			copy = fz_copy_rectangle(CTX, t, fz_make_rect(a[0] + b[0], a[1] + b[1], a[2] + b[0], a[3] + b[1]), 1);
			if (i)
				fz_append_byte(CTX, buf, ',');
			json_str(CTX, buf, copy ? copy : "");
			fz_free(CTX, copy);
			copy = NULL;
		}
		fz_append_byte(CTX, buf, ']');
		s = buffer_to_string(CTX, buf);
	}
	fz_always(CTX)
	{
		fz_free(CTX, copy);
		fz_drop_buffer(CTX, buf);
		fz_drop_stext_page(CTX, t);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

int fo_pdf_area_pdf(fo_ctx *c, fo_page *p, const float area[4], int rot, unsigned char **data, size_t *len)
{
	pdf_page *page = pdf_page_from_fz_page(CTX, (fz_page *)p);
	pdf_document *dst = NULL;
	pdf_graft_map *map = NULL;
	fz_buffer *buf = NULL;
	fz_output *out = NULL;
	*data = NULL;
	*len = 0;
	if (!page)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return -1;
	}
	fz_var(dst);
	fz_var(map);
	fz_var(buf);
	fz_var(out);
	fz_try(CTX)
	{
		pdf_write_options opts = pdf_default_write_options;
		fz_matrix ctm;
		fz_rect r;
		pdf_obj *np;
		int idx = pdf_lookup_page_number(CTX, page->doc, page->obj);
		dst = pdf_create_document(CTX);
		map = pdf_new_graft_map(CTX, dst);
		pdf_graft_mapped_page(CTX, map, -1, page->doc, idx);
		/* The page itself, vector and all, shown only within the area. */
		pdf_page_transform(CTX, page, NULL, &ctm);
		r = fz_transform_rect(fz_make_rect(area[0], area[1], area[2], area[3]), fz_invert_matrix(ctm));
		np = pdf_lookup_page_obj(CTX, dst, 0);
		pdf_dict_put_rect(CTX, np, PDF_NAME(MediaBox), r);
		pdf_dict_put_rect(CTX, np, PDF_NAME(CropBox), r);
		pdf_dict_del(CTX, np, PDF_NAME(TrimBox));
		pdf_dict_del(CTX, np, PDF_NAME(BleedBox));
		pdf_dict_del(CTX, np, PDF_NAME(ArtBox));
		if (rot)
			pdf_dict_put_int(CTX, np, PDF_NAME(Rotate), ((pdf_dict_get_inheritable_int(CTX, page->obj, PDF_NAME(Rotate)) + rot) % 360 + 360) % 360);
		buf = fz_new_buffer(CTX, 4096);
		out = fz_new_output_with_buffer(CTX, buf);
		opts.do_compress = 1;
		opts.do_compress_images = 1;
		opts.do_compress_fonts = 1;
		opts.do_garbage = 1;
		pdf_write_document(CTX, dst, out, &opts);
		fz_close_output(CTX, out);
		take_buffer(CTX, buf, data, len);
	}
	fz_always(CTX)
	{
		fz_drop_output(CTX, out);
		fz_drop_buffer(CTX, buf);
		pdf_drop_graft_map(CTX, map);
		pdf_drop_document(CTX, dst);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}

/* ---------------------------------------------------------------- tables */

/* The grid line nearest to v. */
static int grid_at(fz_stext_grid_positions *g, float v)
{
	int best = 0;
	for (int i = 1; i < g->len; i++)
		if (fabsf(g->list[i].pos - v) < fabsf(g->list[best].pos - v))
			best = i;
	return best;
}

static int slot(const float *lines, int n, float v);
static void grid_table_json(fz_context *ctx, fz_buffer *buf, fz_stext_block *root, const float *xs, int nx, const float *ys, int ny,
	const int *given, int ngiven, const float o[4]);

/* {"r":[bbox],"xs":[column lines],"ys":[row lines],"cells":[[row,col,rows,cols,text]…]}, coordinates relative to o.
 * The table finder gives the lines and its bordered cells that span; the letters are placed as for lines you
 * set (grid_table_json), which also spans group headings over their columns. */
static void table_json(fz_context *ctx, fz_buffer *buf, fz_stext_struct *table, const float o[4])
{
	fz_stext_grid_positions *gx = NULL, *gy = NULL;
	float *xs = NULL, *ys = NULL;
	int *given = NULL, ngiven = 0, cap = 0;
	for (fz_stext_block *b = table->first_block; b; b = b->next)
		if (b->type == FZ_STEXT_BLOCK_GRID)
		{
			gx = b->u.b.xs;
			gy = b->u.b.ys;
		}
	if (!gx || !gy || gx->len < 2 || gy->len < 2)
	{
		fz_append_string(ctx, buf, "null");
		return;
	}
	fz_var(xs);
	fz_var(ys);
	fz_var(given);
	fz_try(ctx)
	{
		xs = fz_malloc(ctx, gx->len * sizeof(float));
		ys = fz_malloc(ctx, gy->len * sizeof(float));
		for (int i = 0; i < gx->len; i++)
			xs[i] = gx->list[i].pos;
		for (int i = 0; i < gy->len; i++)
			ys[i] = gy->list[i].pos;
		for (fz_stext_block *tr = table->first_block; tr; tr = tr->next)
		{
			if (tr->type != FZ_STEXT_BLOCK_STRUCT || !tr->u.s.down || tr->u.s.down->standard != FZ_STRUCTURE_TR)
				continue;
			for (fz_stext_block *td = tr->u.s.down->first_block; td; td = td->next)
			{
				int x0, x1, y0, y1;
				if (td->type != FZ_STEXT_BLOCK_STRUCT || !td->u.s.down || (td->u.s.down->standard != FZ_STRUCTURE_TD && td->u.s.down->standard != FZ_STRUCTURE_TH))
					continue;
				x0 = grid_at(gx, td->bbox.x0), x1 = grid_at(gx, td->bbox.x1);
				y0 = grid_at(gy, td->bbox.y0), y1 = grid_at(gy, td->bbox.y1);
				if (x1 - x0 <= 1 && y1 - y0 <= 1)
					continue;
				if (ngiven == cap)
					given = fz_realloc(ctx, given, (size_t)(cap = cap ? cap * 2 : 16) * 4 * sizeof(int));
				given[4 * ngiven] = y0;
				given[4 * ngiven + 1] = x0;
				given[4 * ngiven + 2] = fz_maxi(1, y1 - y0);
				given[4 * ngiven + 3] = fz_maxi(1, x1 - x0);
				ngiven++;
			}
		}
		grid_table_json(ctx, buf, table->first_block, xs, gx->len, ys, gy->len, given, ngiven, o);
	}
	fz_always(ctx)
	{
		fz_free(ctx, xs);
		fz_free(ctx, ys);
		fz_free(ctx, given);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

static void find_tables(fz_context *ctx, fz_buffer *buf, fz_stext_block *b, const float o[4], int *n)
{
	for (; b; b = b->next)
	{
		if (b->type != FZ_STEXT_BLOCK_STRUCT || !b->u.s.down)
			continue;
		if (b->u.s.down->standard == FZ_STRUCTURE_TABLE)
		{
			if ((*n)++)
				fz_append_byte(ctx, buf, ',');
			table_json(ctx, buf, b->u.s.down, o);
		}
		else
			find_tables(ctx, buf, b->u.s.down->first_block, o, n);
	}
}

static int cmp_float(const void *a, const void *b)
{
	float x = *(const float *)a, y = *(const float *)b;
	return x < y ? -1 : x > y;
}

/* Which slot of the sorted lines v falls in (-1 outside). */
static int slot(const float *lines, int n, float v)
{
	if (n < 2 || v < lines[0] || v > lines[n - 1])
		return -1;
	for (int i = 1; i < n; i++)
		if (v <= lines[i])
			return i - 1;
	return n - 2;
}

static void collect_line_boxes(fz_context *ctx, fz_stext_block *b, fz_rect area, fz_rect **boxes, int *n, int *cap)
{
	for (; b; b = b->next)
	{
		if (b->type == FZ_STEXT_BLOCK_STRUCT && b->u.s.down)
			collect_line_boxes(ctx, b->u.s.down->first_block, area, boxes, n, cap);
		if (b->type != FZ_STEXT_BLOCK_TEXT)
			continue;
		for (fz_stext_line *line = b->u.t.first_line; line; line = line->next)
		{
			float cy = (line->bbox.y0 + line->bbox.y1) / 2, cx = (line->bbox.x0 + line->bbox.x1) / 2;
			if (!line->first_char || cy < area.y0 || cy > area.y1 || line->bbox.x1 < area.x0 || line->bbox.x0 > area.x1)
				continue;
			(void)cx;
			if (*n == *cap)
			{
				*cap = *cap ? *cap * 2 : 64;
				*boxes = fz_realloc(ctx, *boxes, *cap * sizeof(fz_rect));
			}
			(*boxes)[(*n)++] = line->bbox;
		}
	}
}

static int cmp_rect_y(const void *a, const void *b)
{
	const fz_rect *x = a, *y = b;
	return x->y0 < y->y0 ? -1 : x->y0 > y->y0;
}

/* Row lines from the text itself: lines that overlap up and down share a row. */
static float *rows_from_lines(fz_context *ctx, fz_stext_page *t, fz_rect area, int *count)
{
	fz_rect *boxes = NULL;
	float *ys = NULL;
	int n = 0, cap = 0, k = 0;
	fz_var(boxes);
	fz_try(ctx)
	{
		collect_line_boxes(ctx, t->first_block, area, &boxes, &n, &cap);
		qsort(boxes, n, sizeof(fz_rect), cmp_rect_y);
		ys = fz_malloc(ctx, (n + 2) * sizeof(float));
		ys[k++] = area.y0;
		for (int i = 0; i < n;)
		{
			float bottom = boxes[i].y1;
			int j = i + 1;
			while (j < n && boxes[j].y0 < bottom - 0.3f * (boxes[j].y1 - boxes[j].y0))
			{
				bottom = fz_max(bottom, boxes[j].y1);
				j++;
			}
			if (j < n)
				ys[k++] = (bottom + boxes[j].y0) / 2;
			i = j;
		}
		ys[k++] = area.y1;
	}
	fz_always(ctx)
		fz_free(ctx, boxes);
	fz_catch(ctx)
	{
		fz_free(ctx, ys);
		fz_rethrow(ctx);
	}
	*count = k;
	return ys;
}

static int is_letter(int c)
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 0xC0;
}

/* Text lines under `root` (depth-first, structure included), in reading order. */
static fz_stext_line **table_lines(fz_context *ctx, fz_stext_block *root, int *count)
{
	fz_stext_line **lines = NULL;
	int n = 0, cap = 0;
	fz_stext_block *stack[32];
	int depth = 0;
	fz_stext_block *b = root;
	fz_try(ctx)
	{
		while (b || depth)
		{
			if (!b)
			{
				b = stack[--depth]->next;
				continue;
			}
			if (b->type == FZ_STEXT_BLOCK_STRUCT && b->u.s.down && depth < 32)
			{
				stack[depth++] = b;
				b = b->u.s.down->first_block;
				continue;
			}
			if (b->type == FZ_STEXT_BLOCK_TEXT)
				for (fz_stext_line *line = b->u.t.first_line; line; line = line->next)
				{
					if (n == cap)
						lines = fz_realloc(ctx, lines, (size_t)(cap = cap ? cap * 2 : 64) * sizeof(*lines));
					lines[n++] = line;
				}
			b = b->next;
		}
	}
	fz_catch(ctx)
	{
		fz_free(ctx, lines);
		fz_rethrow(ctx);
	}
	*count = n;
	return lines;
}

/* A letter in a table: its extent, baseline (doubled, rounded), size, cell, and whether it's a letter. */
typedef struct
{
	float x0, x1, base, size;
	int row, col, letter;
} glyph_at;

/* By row, then line (baseline), then left to right. */
static int cmp_glyph_at(const void *a, const void *b)
{
	const glyph_at *p = a, *q = b;
	if (p->row != q->row)
		return p->row - q->row;
	if (p->base != q->base)
		return p->base < q->base ? -1 : 1;
	return p->x0 < q->x0 ? -1 : p->x0 > q->x0;
}

/* Cells [r, r+rs) x [c, c+cs) become one, owned by its top-left cell. Spans it overlaps are taken in (the area
 * grows to cover them), so no cell is ever owned by one that is itself taken over, and no text is lost. */
static void span_cells(int *owner, int *spanh, int *spanw, int w, int h, int r, int c, int rs, int cs)
{
	int r1 = fz_mini(r + rs, h), c1 = fz_mini(c + cs, w), grew = 1, k;
	if (r1 - r < 1 || c1 - c < 1 || (r1 - r == 1 && c1 - c == 1))
		return;
	while (grew)
	{
		grew = 0;
		for (int y = r; y < r1; y++)
			for (int x = c; x < c1; x++)
			{
				int o = owner[x + y * w] >= 0 ? owner[x + y * w] : x + y * w;
				int oy = o / w, ox = o % w;
				if (oy < r || ox < c || oy + spanh[o] > r1 || ox + spanw[o] > c1)
				{
					r = fz_mini(r, oy), c = fz_mini(c, ox);
					r1 = fz_maxi(r1, oy + spanh[o]), c1 = fz_maxi(c1, ox + spanw[o]);
					grew = 1;
				}
			}
	}
	k = c + r * w;
	for (int y = r; y < r1; y++)
		for (int x = c; x < c1; x++)
		{
			int i = x + y * w;
			owner[i] = i == k ? -1 : k;
			spanh[i] = spanw[i] = 1;
		}
	spanh[k] = r1 - r;
	spanw[k] = c1 - c;
}

/* The table on these column and row lines: every letter goes to the cell its middle falls in (lines of a cell
 * joined by spaces). Cells can span: the `given` ones ([row, col, rows, cols] each, e.g. bordered cells the
 * table finder saw), and a phrase that crosses column lines with no more than word spacing (a group heading
 * such as "Three months ended June 30," over its columns; figures in neighbouring columns never do). Text
 * comes from the lines under `root`. Same JSON as table_json. */
static void grid_table_json(fz_context *ctx, fz_buffer *buf, fz_stext_block *root, const float *xs, int nx, const float *ys, int ny,
	const int *given, int ngiven, const float o[4])
{
	int w = nx - 1, h = ny - 1, first = 1, nlines = 0;
	fz_buffer **cells = NULL;
	fz_stext_line **last = NULL, **lines = NULL;
	int *owner = NULL, *spanh = NULL, *spanw = NULL;
	fz_var(cells);
	fz_var(last);
	fz_var(lines);
	fz_var(owner);
	fz_var(spanh);
	fz_var(spanw);
	fz_try(ctx)
	{
		cells = fz_calloc(ctx, (size_t)w * h, sizeof(fz_buffer *));
		last = fz_calloc(ctx, (size_t)w * h, sizeof(fz_stext_line *));
		owner = fz_malloc(ctx, (size_t)w * h * sizeof(int));
		spanh = fz_malloc(ctx, (size_t)w * h * sizeof(int));
		spanw = fz_malloc(ctx, (size_t)w * h * sizeof(int));
		for (int i = 0; i < w * h; i++)
			owner[i] = -1, spanh[i] = spanw[i] = 1;
		for (int i = 0; i < ngiven; i++)
			span_cells(owner, spanh, spanw, w, h, given[4 * i], given[4 * i + 1], given[4 * i + 2], given[4 * i + 3]);
		lines = table_lines(ctx, root, &nlines);

		/* Phrases across column lines: letters on one baseline, left to right, no more than word spacing
		 * apart (the table finder may already have cut the text lines at its cells). */
		{
			int nglyph = 0, gcap = 0;
			glyph_at *g = NULL;
			fz_var(g);
			fz_try(ctx)
			{
				for (int l = 0; l < nlines; l++)
					for (fz_stext_char *ch = lines[l]->first_char; ch; ch = ch->next)
					{
						fz_rect q;
						int x, y;
						if (ch->c == ' ')
							continue;
						q = fz_rect_from_quad(ch->quad);
						x = slot(xs, nx, (q.x0 + q.x1) / 2), y = slot(ys, ny, (q.y0 + q.y1) / 2);
						if (x < 0 || y < 0)
							continue;
						if (nglyph == gcap)
							g = fz_realloc(ctx, g, (size_t)(gcap = gcap ? gcap * 2 : 256) * sizeof(*g));
						g[nglyph++] = (glyph_at){ q.x0, q.x1, roundf((q.y0 + q.y1)), ch->size, y, x, is_letter(ch->c) };
					}
				qsort(g, nglyph, sizeof(*g), cmp_glyph_at);
				for (int i = 0; i < nglyph;)
				{
					int j = i + 1, cmin = g[i].col, cmax = g[i].col, letters = g[i].letter;
					while (j < nglyph && g[j].row == g[i].row && fabsf(g[j].base - g[j - 1].base) <= 1 &&
						   g[j].x0 - g[j - 1].x1 < 0.6f * g[j].size && g[j].x0 - g[j - 1].x1 > -0.5f * g[j].size)
					{
						cmin = fz_mini(cmin, g[j].col);
						cmax = fz_maxi(cmax, g[j].col);
						letters += g[j].letter;
						j++;
					}
					if (cmax > cmin && letters)
						span_cells(owner, spanh, spanw, w, h, g[i].row, cmin, 1, cmax - cmin + 1);
					i = j;
				}
			}
			fz_always(ctx)
				fz_free(ctx, g);
			fz_catch(ctx)
				fz_rethrow(ctx);
		}

		/* Letters into their cells (a spanned cell's into the cell that owns it). */
		for (int l = 0; l < nlines; l++)
			for (fz_stext_char *ch = lines[l]->first_char; ch; ch = ch->next)
			{
				fz_rect q = fz_rect_from_quad(ch->quad);
				int x = slot(xs, nx, (q.x0 + q.x1) / 2), y = slot(ys, ny, (q.y0 + q.y1) / 2), k;
				if (x < 0 || y < 0)
					continue;
				k = x + y * w;
				if (owner[k] >= 0)
					k = owner[k];
				if (!cells[k])
					cells[k] = fz_new_buffer(ctx, 32);
				else if (last[k] != lines[l] && cells[k]->len && cells[k]->data[cells[k]->len - 1] != ' ')
				{
					fz_buffer *c = cells[k];
					/* "operat-" then "ions": one word. */
					if (c->len >= 2 && c->data[c->len - 1] == '-' && is_letter(c->data[c->len - 2]) && ch->c >= 'a' && ch->c <= 'z')
						c->len--;
					else
						fz_append_byte(ctx, c, ' ');
				}
				last[k] = lines[l];
				fz_append_rune(ctx, cells[k], ch->c);
			}

		fz_append_string(ctx, buf, "{\"r\":");
		put_bbox(ctx, buf, fz_make_rect(xs[0], ys[0], xs[nx - 1], ys[ny - 1]), o);
		fz_append_string(ctx, buf, ",\"xs\":[");
		for (int i = 0; i < nx; i++)
			json_printf(ctx, buf, i ? ",%g" : "%g", xs[i] - o[0]);
		fz_append_string(ctx, buf, "],\"ys\":[");
		for (int i = 0; i < ny; i++)
			json_printf(ctx, buf, i ? ",%g" : "%g", ys[i] - o[1]);
		fz_append_string(ctx, buf, "],\"cells\":[");
		for (int y = 0; y < h; y++)
			for (int x = 0; x < w; x++)
			{
				int k = x + y * w;
				fz_buffer *c = cells[k];
				/* Covered by another cell; or empty and not spanning (a spanning one keeps its merge). */
				if (owner[k] >= 0 || (!c && spanh[k] == 1 && spanw[k] == 1))
					continue;
				fz_append_printf(ctx, buf, "%s[%d,%d,%d,%d,", first ? "" : ",", y, x, spanh[k], spanw[k]);
				if (c)
				{
					while (c->len && c->data[c->len - 1] == ' ')
						c->len--;
					fz_terminate_buffer(ctx, c);
					json_str(ctx, buf, fz_string_from_buffer(ctx, c));
				}
				else
					fz_append_string(ctx, buf, "\"\"");
				fz_append_byte(ctx, buf, ']');
				first = 0;
			}
		fz_append_string(ctx, buf, "]}");
	}
	fz_always(ctx)
	{
		for (int i = 0; cells && i < w * h; i++)
			fz_drop_buffer(ctx, cells[i]);
		fz_free(ctx, cells);
		fz_free(ctx, last);
		fz_free(ctx, lines);
		fz_free(ctx, owner);
		fz_free(ctx, spanh);
		fz_free(ctx, spanw);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

static fz_stext_page *table_text(fz_context *ctx, fz_display_list *l, int hunt)
{
	fz_stext_options opts;
	fz_init_stext_options(ctx, &opts);
	opts.flags |= FZ_STEXT_COLLECT_VECTORS | FZ_STEXT_ACCURATE_BBOXES | (hunt ? FZ_STEXT_TABLE_HUNT : 0);
	/* A bordered cell is one cell, however many lines of text it has. */
	opts.table_hunt_options.vertically_collapse_bordered_cells = FZ_TABLE_HUNT_VERTICAL_COLLAPSE_YES;
	return fz_new_stext_page_from_display_list(ctx, l, &opts);
}

char *fo_tables_json(fo_ctx *c, fo_list *l, const float b[4])
{
	fz_stext_page *t = NULL;
	fz_buffer *buf = NULL;
	char *s = NULL;
	fz_var(t);
	fz_var(buf);
	fz_try(CTX)
	{
		int n = 0;
		t = table_text(CTX, (fz_display_list *)l, 1);
		buf = fz_new_buffer(CTX, 1024);
		fz_append_byte(CTX, buf, '[');
		find_tables(CTX, buf, t->first_block, b, &n);
		fz_append_byte(CTX, buf, ']');
		s = buffer_to_string(CTX, buf);
	}
	fz_always(CTX)
	{
		fz_drop_stext_page(CTX, t);
		fz_drop_buffer(CTX, buf);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

char *fo_table_in_json(fo_ctx *c, fo_list *l, const float b[4], const float area[4], const float *cols, int ncols, const float *rows, int nrows)
{
	fz_stext_page *t = NULL;
	fz_buffer *buf = NULL;
	fz_stext_grid_positions *xpos = NULL, *ypos = NULL;
	float *colx = NULL;
	char *s = NULL;
	fz_var(t);
	fz_var(buf);
	fz_var(xpos);
	fz_var(ypos);
	fz_var(colx);
	fz_try(CTX)
	{
		fz_rect r = fz_make_rect(area[0] + b[0], area[1] + b[1], area[2] + b[0], area[3] + b[1]);
		fz_table_hunt_options opts;
		int n = 0;
		fz_init_table_hunt_options(CTX, &opts);
		opts.vertically_collapse_bordered_cells = FZ_TABLE_HUNT_VERTICAL_COLLAPSE_YES;
		t = table_text(CTX, (fz_display_list *)l, 0);
		buf = fz_new_buffer(CTX, 1024);
		fz_append_byte(CTX, buf, '[');
		if (ncols >= 2)
		{
			/* Column lines exactly as given; row lines too if given, else as the table finder
			 * proposes them, or from the text lines when it proposes none. */
			float *xs = colx = fz_malloc(CTX, ncols * sizeof(float)), *ys = NULL;
			int ny = 0;
			for (int i = 0; i < ncols; i++)
				xs[i] = cols[i] + b[0];
			qsort(xs, ncols, sizeof(float), cmp_float);
			r.x0 = xs[0];
			r.x1 = xs[ncols - 1];
			if (nrows >= 2)
			{
				ys = fz_malloc(CTX, nrows * sizeof(float));
				for (int i = 0; i < nrows; i++)
					ys[i] = rows[i] + b[1];
				qsort(ys, nrows, sizeof(float), cmp_float);
				ny = nrows;
				r.y0 = ys[0];
				r.y1 = ys[ny - 1];
			}
			else if (fz_propose_table_within_bounds(CTX, t, r, &xpos, &ypos, &opts) && ypos && ypos->len >= 2)
			{
				ys = fz_malloc(CTX, ypos->len * sizeof(float));
				for (int i = 0; i < ypos->len; i++)
					ys[i] = ypos->list[i].pos;
				ny = ypos->len;
			}
			else
				ys = rows_from_lines(CTX, t, r, &ny);
			fz_try(CTX)
				grid_table_json(CTX, buf, t->first_block, xs, ncols, ys, ny, NULL, 0, b);
			fz_always(CTX)
				fz_free(CTX, ys);
			fz_catch(CTX)
				fz_rethrow(CTX);
		}
		else
		{
			fz_find_table_within_bounds(CTX, t, r, &opts);
			find_tables(CTX, buf, t->first_block, b, &n);
		}
		fz_append_byte(CTX, buf, ']');
		s = buffer_to_string(CTX, buf);
	}
	fz_always(CTX)
	{
		fz_free(CTX, xpos);
		fz_free(CTX, ypos);
		fz_free(CTX, colx);
		fz_drop_stext_page(CTX, t);
		fz_drop_buffer(CTX, buf);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

/* ---------------------------------------------------------------- text */

fo_text *fo_text_new(fo_ctx *c, fo_list *l)
{
	fz_stext_page *t = NULL;
	fz_stext_options opts;
	fz_try(CTX)
	{
		fz_init_stext_options(CTX, &opts);
		opts.flags |= FZ_STEXT_DEHYPHENATE;
		t = fz_new_stext_page_from_display_list(CTX, (fz_display_list *)l, &opts);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return (fo_text *)t;
}

void fo_text_drop(fo_ctx *c, fo_text *t) { fz_drop_stext_page(CTX, (fz_stext_page *)t); }

static void put_quad(float *out, fz_quad q, const float b[4])
{
	out[0] = q.ul.x - b[0]; out[1] = q.ul.y - b[1];
	out[2] = q.ur.x - b[0]; out[3] = q.ur.y - b[1];
	out[4] = q.ll.x - b[0]; out[5] = q.ll.y - b[1];
	out[6] = q.lr.x - b[0]; out[7] = q.lr.y - b[1];
}

/*
 * Character ranges. Positions in a page's text count characters the way MuPDF's selection does
 * (text blocks, their lines, their characters, in order), and a range is [from, to). Word,
 * paragraph and page selections are found as ranges and drawn and copied as ranges, never
 * turned back into points: MuPDF finds the character at a point with its nearest line, which
 * takes a point a little off a line's middle as that line's start (or end).
 *
 * A drag's two ends are found here too (place_at), not by MuPDF: it goes by height alone, so a press between two
 * lines, or on the top of a letter, was taken as being in whatever line of another column had its middle nearest,
 * and everything between that and the end of the drag was selected.
 */

/* Where a line is, along it (u) and across it (v, growing downwards for level text), and where a point is to that. */
typedef struct
{
	fz_point u, v;
	float u0, u1, v0, v1;
	float du, dv;	/* how far outside the point is (0: within) */
	float pu, pv;
} line_place;

static float along(fz_point dir, fz_point p)
{
	return dir.x * p.x + dir.y * p.y;
}

static line_place place_line(fz_stext_line *line, fz_point p)
{
	line_place r;
	fz_stext_char *ch;
	r.u = line->dir;
	r.v = fz_make_point(-line->dir.y, line->dir.x);
	r.u0 = r.v0 = 1e30f;
	r.u1 = r.v1 = -1e30f;
	for (ch = line->first_char; ch; ch = ch->next)
	{
		fz_point at[4] = { ch->quad.ul, ch->quad.ur, ch->quad.ll, ch->quad.lr };
		for (int i = 0; i < 4; i++)
		{
			float u = along(r.u, at[i]), v = along(r.v, at[i]);
			r.u0 = fz_min(r.u0, u);
			r.u1 = fz_max(r.u1, u);
			r.v0 = fz_min(r.v0, v);
			r.v1 = fz_max(r.v1, v);
		}
	}
	r.pu = along(r.u, p);
	r.pv = along(r.v, p);
	r.du = r.pu < r.u0 ? r.u0 - r.pu : r.pu > r.u1 ? r.pu - r.u1 : 0;
	r.dv = r.pv < r.v0 ? r.v0 - r.pv : r.pv > r.v1 ? r.pv - r.v1 : 0;
	return r;
}

/* Nothing but spaces: nothing to press on or to show as selected. (Recognized text saved by versions up to 0.9.19
 * has some as large as the photos and frames they were read from.) */
static int blank_line(fz_stext_line *line)
{
	fz_stext_char *ch;
	for (ch = line->first_char; ch; ch = ch->next)
		if (!fz_is_unicode_whitespace(ch->c))
			return 0;
	return 1;
}

static float outside(float p, float a, float b)
{
	return p < a ? a - p : p > b ? p - b : 0;
}

/*
 * The line a point is on, or nearest to it, and where the page's characters are at its start. A line at the point's
 * height goes before the nearest when it's in the same column (it lies over or under it), so a drag that runs on past
 * the end of a short line stays in that line. (By lines only: a block can hold the end of one column and the start of
 * the next, and covers everything between them.)
 */
static fz_stext_line *nearest_line(fz_stext_page *page, fz_point p, int *start, line_place *where)
{
	fz_stext_line *best = NULL;
	line_place near_ = { 0 };
	for (int pass = 0; pass < 2; pass++)
	{
		float best_d = 1e30f, best_off = 1e30f;
		int idx = 0;
		for (fz_stext_block *block = page->first_block; block; block = block->next)
		{
			if (block->type != FZ_STEXT_BLOCK_TEXT)
				continue;
			for (fz_stext_line *line = block->u.t.first_line; line; line = line->next)
			{
				line_place r = place_line(line, p);
				/* Of two it's on (their boxes can overlap), the one whose middle is nearer. */
				float d = pass ? r.du : r.du * r.du + r.dv * r.dv;
				float off = fabsf(r.pv - (r.v0 + r.v1) / 2);
				int same_column = r.dv == 0 && along(r.u, near_.u) > 0.99f && r.u0 < near_.u1 && r.u1 > near_.u0;
				if ((!pass || same_column) && (d < best_d || (d == best_d && off < best_off)) && !blank_line(line))
				{
					best = line;
					best_d = d;
					best_off = off;
					*where = r;
					*start = idx;
				}
				for (fz_stext_char *ch = line->first_char; ch; ch = ch->next)
					idx++;
			}
		}
		if (!best || where->dv == 0)
			break;
		near_ = *where;
	}
	return best;
}

/* The place between two characters nearest a point (0: before the page's first), or -1 without text. */
static int place_at(fz_stext_page *page, fz_point p)
{
	int idx = 0, at;
	line_place r;
	float best = 1e30f;
	fz_stext_char *ch;
	fz_stext_line *line = nearest_line(page, p, &idx, &r);
	if (!line)
		return -1;
	at = idx;
	/* Well above or under it, where there's no line: all of it is meant. */
	if (r.dv > r.v1 - r.v0 && r.pv < r.v0)
		return idx;
	for (ch = line->first_char; ch; ch = ch->next, idx++)
	{
		int rtl = ch->bidi & 1;
		float before = fabsf(along(r.u, rtl ? ch->quad.lr : ch->quad.ll) - r.pu);
		float after = fabsf(along(r.u, rtl ? ch->quad.ll : ch->quad.lr) - r.pu);
		if (before < best)
		{
			best = before;
			at = idx;
		}
		if (after < best)
		{
			best = after;
			at = idx + 1;
		}
	}
	return r.dv > r.v1 - r.v0 ? idx : at;
}

/* The characters a drag from one point to another takes: [from, to). 0 if none. */
static int drag_range(fz_stext_page *page, const float b[4], float ax, float ay, float bx, float by, int *from, int *to)
{
	int x = place_at(page, fz_make_point(ax + b[0], ay + b[1]));
	int y = place_at(page, fz_make_point(bx + b[0], by + b[1]));
	*from = fz_mini(x, y);
	*to = fz_maxi(x, y);
	return x >= 0 && y >= 0 && x != y;
}

int fo_text_highlight(fo_ctx *c, fo_text *t, const float b[4], float ax, float ay, float bx, float by, float *out, int max)
{
	int from, to;
	return drag_range((fz_stext_page *)t, b, ax, ay, bx, by, &from, &to) ? fo_text_range_quads(c, t, b, from, to, out, max) : 0;
}

/* A character that ends a word (spaces, and punctuation around words; hyphens and apostrophes stay in). */
static int select_break(int ch)
{
	if (fz_is_unicode_whitespace(ch))
		return 1;
	return (ch > 0 && ch < 128 && strchr(",.;:!?()[]{}<>\"/\\|", ch) != NULL)
		|| ch == 0x201C || ch == 0x201D || ch == 0x2018 || ch == 0x2019 || ch == 0x00AB || ch == 0x00BB
		|| ch == 0x2013 || ch == 0x2014 || ch == 0x2026;
}

/*
 * The range of the word (mode 3) or paragraph (4) nearest a point, or the whole page (5).
 * Nearest in both directions: a fingertip lands anywhere on a line, or between two. Returns 0
 * when there is no text there (within a couple of character heights) or on the page.
 */
int fo_text_snap_range(fo_ctx *c, fo_text *t, const float b[4], float x, float y, int mode, int *from, int *to)
{
	fz_stext_page *page = (fz_stext_page *)t;
	fz_stext_block *block, *best_block = NULL;
	fz_stext_line *line, *best_line = NULL;
	fz_stext_char *ch, *best = NULL;
	fz_point p = fz_make_point(x + b[0], y + b[1]);
	float best_d = 1e30f;
	int idx = 0, best_idx = 0, line0 = 0, block0 = 0, best_line0 = 0, best_block0 = 0;
	for (block = page->first_block; block; block = block->next)
	{
		if (block->type != FZ_STEXT_BLOCK_TEXT)
			continue;
		block0 = idx;
		for (line = block->u.t.first_line; line; line = line->next)
		{
			int blank = blank_line(line);
			line0 = idx;
			for (ch = line->first_char; ch; ch = ch->next, idx++)
			{
				fz_rect r;
				float dx, dy, d;
				if (mode == 5 || blank)
					continue;
				r = fz_rect_from_quad(ch->quad);
				dx = p.x < r.x0 ? r.x0 - p.x : p.x > r.x1 ? p.x - r.x1 : 0;
				dy = p.y < r.y0 ? r.y0 - p.y : p.y > r.y1 ? p.y - r.y1 : 0;
				d = dx * dx + dy * dy;
				if (d < best_d)
				{
					best_d = d;
					best = ch;
					best_idx = idx;
					best_line = line;
					best_line0 = line0;
					best_block = block;
					best_block0 = block0;
				}
			}
		}
	}
	if (mode == 5)
	{
		*from = 0;
		*to = idx;
		return idx > 0;
	}
	if (!best || best_d > 4 * best->size * best->size)
		return 0;
	if (mode == 4)
	{
		int n = 0;
		for (line = best_block->u.t.first_line; line; line = line->next)
			for (ch = line->first_char; ch; ch = ch->next)
				n++;
		*from = best_block0;
		*to = best_block0 + n;
		return 1;
	}
	/* The run of word characters holding the nearest one (or that one alone, if it's a break). */
	if (select_break(best->c))
	{
		*from = best_idx;
		*to = best_idx + 1;
		return 1;
	}
	{
		int i = best_line0, start = best_line0, end = -1;
		for (ch = best_line->first_char; ch; ch = ch->next, i++)
		{
			if (select_break(ch->c))
			{
				if (i > best_idx)
				{
					end = i;
					break;
				}
				start = i + 1;
			}
		}
		*from = start;
		*to = end < 0 ? i : end;
	}
	return 1;
}

/* One quad per line for the characters in [from, to), as MuPDF highlights a selection. */
int fo_text_range_quads(fo_ctx *c, fo_text *t, const float b[4], int from, int to, float *out, int max)
{
	fz_stext_block *block;
	fz_stext_line *line;
	fz_stext_char *ch;
	int idx = 0, n = 0;
	for (block = ((fz_stext_page *)t)->first_block; block && idx < to; block = block->next)
	{
		if (block->type != FZ_STEXT_BLOCK_TEXT)
			continue;
		for (line = block->u.t.first_line; line && idx < to; line = line->next)
		{
			fz_stext_char *first = NULL, *last = NULL;
			for (ch = line->first_char; ch; ch = ch->next, idx++)
				if (idx >= from && idx < to)
				{
					if (!first)
						first = ch;
					last = ch;
				}
			if (first && n < max && !blank_line(line))
			{
				fz_quad q;
				q.ul = first->quad.ul;
				q.ll = first->quad.ll;
				q.ur = last->quad.ur;
				q.lr = last->quad.lr;
				put_quad(out + 8 * n, q, b);
				n++;
			}
		}
	}
	return n;
}

/* The text of [from, to), each line ended by `eol`, as MuPDF copies a selection. */
static char *copy_range(fo_ctx *c, fo_text *t, int from, int to, const char *eol)
{
	fz_buffer *buf = NULL;
	unsigned char *s = NULL;
	fz_var(buf);
	fz_try(CTX)
	{
		fz_stext_block *block;
		fz_stext_line *line;
		fz_stext_char *ch;
		int idx = 0;
		buf = fz_new_buffer(CTX, 1024);
		for (block = ((fz_stext_page *)t)->first_block; block && idx < to; block = block->next)
		{
			if (block->type != FZ_STEXT_BLOCK_TEXT)
				continue;
			for (line = block->u.t.first_line; line && idx < to; line = line->next)
			{
				int any = 0;
				for (ch = line->first_char; ch; ch = ch->next, idx++)
					if (idx >= from && idx < to)
					{
						fz_append_rune(CTX, buf, ch->c < 32 ? FZ_REPLACEMENT_CHARACTER : ch->c);
						any = 1;
					}
				/* MuPDF ends every line it took characters from, except the one the range stops in or at the end of. */
				if (any && idx < to)
					fz_append_string(CTX, buf, eol);
			}
		}
		fz_terminate_buffer(CTX, buf);
		fz_buffer_extract(CTX, buf, &s);
	}
	fz_always(CTX)
		fz_drop_buffer(CTX, buf);
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return (char *)s;
}

char *fo_text_range_copy(fo_ctx *c, fo_text *t, int from, int to)
{
	return copy_range(c, t, from, to, "\n");
}

/* Whole words (mode 1) or lines (2) from one point to another: one quad, from the first one's start to the last
 * one's end. */
int fo_text_snap(fo_ctx *c, fo_text *t, const float b[4], float ax, float ay, float bx, float by, int mode, float *out)
{
	fz_stext_page *page = (fz_stext_page *)t;
	fz_stext_char *ends[2][2] = { { NULL, NULL }, { NULL, NULL } };
	int at[2] = { 0, 0 }, lo;
	fz_quad q;
	(void)c;
	for (int i = 0; i < 2; i++)
	{
		int idx = 0, n;
		line_place r;
		float best = 1e30f;
		fz_stext_char *ch, *on = NULL;
		fz_stext_line *line = nearest_line(page, fz_make_point((i ? bx : ax) + b[0], (i ? by : ay) + b[1]), &idx, &r);
		if (!line)
			return 0;
		/* The character under the point, not the gap nearest it: that can be the next word's side. */
		for (ch = line->first_char, n = idx; ch; ch = ch->next, n++)
		{
			float u0 = along(r.u, ch->quad.ll), u1 = along(r.u, ch->quad.lr);
			float d = outside(r.pu, fz_min(u0, u1), fz_max(u0, u1));
			if (d < best)
			{
				best = d;
				on = ch;
				at[i] = n;
			}
		}
		ends[i][0] = line->first_char;
		ends[i][1] = line->last_char;
		if (mode == 1)
		{
			int past = 0;
			for (ch = line->first_char; ch; ch = ch->next)
			{
				past |= ch == on;
				/* (A space itself goes with the word before it, as double clicks do.) */
				if (ch != on && ch->c == ' ' && !past && ch->next)
					ends[i][0] = ch->next;
				if (past && ch->next && ch->next->c == ' ')
				{
					ends[i][1] = ch;
					break;
				}
				if (ch == on && ch->c == ' ')
				{
					ends[i][1] = ch;
					break;
				}
			}
		}
	}
	lo = at[1] < at[0];
	q.ul = ends[lo][0]->quad.ul;
	q.ll = ends[lo][0]->quad.ll;
	q.ur = ends[!lo][1]->quad.ur;
	q.lr = ends[!lo][1]->quad.lr;
	put_quad(out, q, b);
	return 1;
}

char *fo_text_copy(fo_ctx *c, fo_text *t, const float b[4], float ax, float ay, float bx, float by)
{
	int from, to;
	return drag_range((fz_stext_page *)t, b, ax, ay, bx, by, &from, &to) ? copy_range(c, t, from, to, "\r\n") : NULL;
}

char *fo_text_all(fo_ctx *c, fo_text *t)
{
	fz_buffer *b = NULL;
	char *s = NULL;
	fz_var(b);
	fz_try(CTX)
	{
		b = fz_new_buffer_from_stext_page(CTX, (fz_stext_page *)t);
		s = buffer_to_string(CTX, b);
	}
	fz_always(CTX)
		fz_drop_buffer(CTX, b);
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

int fo_text_char_count(fo_ctx *c, fo_text *t)
{
	int n = 0;
	fz_stext_block *block;
	fz_stext_line *line;
	fz_stext_char *ch;
	(void)c;
	for (block = ((fz_stext_page *)t)->first_block; block; block = block->next)
	{
		if (block->type != FZ_STEXT_BLOCK_TEXT)
			continue;
		for (line = block->u.t.first_line; line; line = line->next)
			for (ch = line->first_char; ch; ch = ch->next)
				if (ch->c > 32)
					n++;
	}
	return n;
}

char *fo_text_search_json(fo_ctx *c, fo_text *t, const float b[4], const char *needle)
{
	enum { MAX_HITS = 1000 };
	fz_quad *quads = NULL;
	int *marks = NULL;
	fz_buffer *buf = NULL;
	char *s = NULL;
	fz_var(quads);
	fz_var(marks);
	fz_var(buf);
	fz_try(CTX)
	{
		int n;
		quads = fz_malloc_array(CTX, MAX_HITS, fz_quad);
		marks = fz_malloc_array(CTX, MAX_HITS, int);
		n = fz_search_stext_page(CTX, (fz_stext_page *)t, needle, marks, quads, MAX_HITS);
		buf = fz_new_buffer(CTX, 256);
		fz_append_byte(CTX, buf, '[');
		for (int i = 0; i < n; i++)
		{
			float q[8];
			if (i == 0)
				fz_append_byte(CTX, buf, '[');
			else if (marks[i])
				fz_append_string(CTX, buf, "],[");
			else
				fz_append_byte(CTX, buf, ',');
			put_quad(q, quads[i], b);
			json_printf(CTX, buf, "%g,%g,%g,%g,%g,%g,%g,%g", q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]);
		}
		if (n > 0)
			fz_append_byte(CTX, buf, ']');
		fz_append_byte(CTX, buf, ']');
		s = buffer_to_string(CTX, buf);
	}
	fz_always(CTX)
	{
		fz_free(CTX, quads);
		fz_free(CTX, marks);
		fz_drop_buffer(CTX, buf);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

/* ---------------------------------------------------------------- digital signatures */

/* A signer whose signature (CMS) is made by the app: MuPDF hands us the bytes to
 * sign while it saves, and the callback signs them with the certificate from the
 * Windows store (the token asks for its PIN itself). */
typedef struct
{
	pdf_pkcs7_signer base;
	int refs;
	fo_sign_cb cb;
	void *user;
	size_t max;
	pdf_pkcs7_distinguished_name dn;
} fo_signer;

static pdf_pkcs7_signer *signer_keep(fz_context *ctx, pdf_pkcs7_signer *s)
{
	return fz_keep_imp(ctx, s, &((fo_signer *)s)->refs);
}

static void signer_drop(fz_context *ctx, pdf_pkcs7_signer *s_)
{
	fo_signer *s = (fo_signer *)s_;
	if (fz_drop_imp(ctx, s, &s->refs))
	{
		fz_free(ctx, s->dn.cn);
		fz_free(ctx, s->dn.o);
		fz_free(ctx, s->dn.ou);
		fz_free(ctx, s->dn.email);
		fz_free(ctx, s->dn.c);
		fz_free(ctx, s);
	}
}

static char *dup_or_null(fz_context *ctx, const char *s)
{
	return s && *s ? fz_strdup(ctx, s) : NULL;
}

static pdf_pkcs7_distinguished_name *signer_name(fz_context *ctx, pdf_pkcs7_signer *s_)
{
	fo_signer *s = (fo_signer *)s_;
	pdf_pkcs7_distinguished_name *dn = fz_malloc_struct(ctx, pdf_pkcs7_distinguished_name);
	fz_try(ctx)
	{
		dn->cn = dup_or_null(ctx, s->dn.cn);
		dn->o = dup_or_null(ctx, s->dn.o);
		dn->ou = dup_or_null(ctx, s->dn.ou);
		dn->email = dup_or_null(ctx, s->dn.email);
		dn->c = dup_or_null(ctx, s->dn.c);
	}
	fz_catch(ctx)
	{
		pdf_signature_drop_distinguished_name(ctx, dn);
		fz_rethrow(ctx);
	}
	return dn;
}

static size_t signer_max(fz_context *ctx, pdf_pkcs7_signer *s)
{
	(void)ctx;
	return ((fo_signer *)s)->max;
}

static int signer_digest(fz_context *ctx, pdf_pkcs7_signer *s_, fz_stream *in, unsigned char *digest, size_t len)
{
	fo_signer *s = (fo_signer *)s_;
	fz_buffer *buf = NULL;
	ptrdiff_t n = 0;
	if (!in)
		return 0;
	fz_var(buf);
	fz_try(ctx)
	{
		unsigned char *data;
		size_t dlen, got;
		/* (fz_read_all takes anything over some 200 MB for packed data gone wrong. This is the file itself.) */
		buf = fz_new_buffer(ctx, 1 << 20);
		while ((got = fz_available(ctx, in, 1 << 16)) > 0)
		{
			fz_append_data(ctx, buf, in->rp, got);
			in->rp += got;
		}
		dlen = fz_buffer_storage(ctx, buf, &data);
		n = s->cb(s->user, data, dlen, digest, len);
	}
	fz_always(ctx)
		fz_drop_buffer(ctx, buf);
	fz_catch(ctx)
		fz_rethrow(ctx);
	if (n <= 0)
		fz_throw(ctx, FZ_ERROR_GENERIC, "the document couldn't be signed");
	return (int)n;
}

static void pa_keep_look(fz_context *ctx, pdf_document *doc, pdf_obj *a, int part);

int fo_sign_page(fo_ctx *c, fo_page *p, int num, const float r[4], fo_sign_cb cb, void *user, size_t max,
	const char *const dn[5], const char *reason, const char *location,
	const unsigned char *img, size_t img_len, int flags, int lock, int pdfa)
{
	pdf_page *page = pdf_page_from_fz_page(CTX, (fz_page *)p);
	fo_signer *s = NULL;
	fz_image *image = NULL;
	fz_buffer *ib = NULL;
	pdf_annot *w = NULL;
	if (!page)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return -1;
	}
	fz_var(s);
	fz_var(image);
	fz_var(ib);
	fz_var(w);
	/* One operation: with the undo journal on, every change must be inside one. */
	pdf_begin_operation(CTX, page->doc, "Sign");
	fz_try(CTX)
	{
		char name[64];
		fz_rect rect = fz_make_rect(r[0], r[1], r[2], r[3]);
		s = fz_malloc_struct(CTX, fo_signer);
		s->refs = 1;
		s->base.keep = signer_keep;
		s->base.drop = signer_drop;
		s->base.get_signing_name = signer_name;
		s->base.max_digest_size = signer_max;
		s->base.create_digest = signer_digest;
		s->cb = cb;
		s->user = user;
		s->max = max;
		s->dn.cn = dup_or_null(CTX, dn[0]);
		s->dn.o = dup_or_null(CTX, dn[1]);
		s->dn.ou = dup_or_null(CTX, dn[2]);
		s->dn.email = dup_or_null(CTX, dn[3]);
		s->dn.c = dup_or_null(CTX, dn[4]);

		if (num >= 0)
		{
			/* An empty signature field the form already has. */
			for (w = pdf_first_widget(CTX, page); w; w = pdf_next_widget(CTX, w))
				if (pdf_to_num(CTX, pdf_annot_obj(CTX, w)) == num)
					break;
			if (!w || pdf_widget_type(CTX, w) != PDF_WIDGET_TYPE_SIGNATURE)
				fz_throw(CTX, FZ_ERROR_ARGUMENT, "that isn't a signature field");
			pdf_keep_annot(CTX, w);
			if (pdf_widget_is_signed(CTX, w))
				fz_throw(CTX, FZ_ERROR_ARGUMENT, "that field is already signed");
		}
		else
		{
			snprintf(name, sizeof name, "Signature%d", pdf_count_signatures(CTX, page->doc) + 1);
			w = pdf_create_signature_widget(CTX, page, name);
			/* An empty box makes an invisible signature. */
			pdf_set_annot_rect(CTX, w, fz_is_empty_rect(rect) ? fz_make_rect(0, 0, 0, 0) : rect);
			/* MuPDF locks every form field by default; only when asked. */
			if (!lock)
				pdf_dict_del(CTX, pdf_annot_obj(CTX, w), PDF_NAME(Lock));
		}
		if (img && img_len)
		{
			ib = fz_new_buffer_from_copied_data(CTX, img, img_len);
			image = fz_new_image_from_buffer(CTX, ib);
		}
		pdf_sign_signature(CTX, w, &s->base, flags, image, reason && *reason ? reason : NULL, location && *location ? location : NULL);
		{
			/* MuPDF only draws these in the box; readers (Adobe, ours) look for them in
			 * the signature. They must go in the same revision as the signature: after a
			 * signing MuPDF puts any change in a new revision (not covered by it). */
			pdf_obj *v = pdf_dict_get(CTX, pdf_annot_obj(CTX, w), PDF_NAME(V));
			int was = page->doc->disallow_new_increments;
			page->doc->disallow_new_increments = 1;
			fz_try(CTX)
			{
				if (reason && *reason)
					pdf_dict_put_text_string(CTX, v, PDF_NAME(Reason), reason);
				if (location && *location)
					pdf_dict_put_text_string(CTX, v, PDF_NAME(Location), location);
				if (dn[0] && *dn[0])
					pdf_dict_put_text_string(CTX, v, PDF_NAME(Name), dn[0]);
				/* A file that says it's PDF/A stays so: the signature's look as PDF/A wants it. */
				if (pdfa)
					pa_keep_look(CTX, page->doc, pdf_annot_obj(CTX, w), pdfa);
			}
			fz_always(CTX)
				page->doc->disallow_new_increments = was;
			fz_catch(CTX)
				fz_rethrow(CTX);
		}
		pdf_end_operation(CTX, page->doc);
	}
	fz_always(CTX)
	{
		fz_drop_image(CTX, image);
		fz_drop_buffer(CTX, ib);
		pdf_drop_annot(CTX, w);
		/* The document keeps its own reference until it's saved. */
		if (s)
			pdf_drop_signer(CTX, &s->base);
	}
	fz_catch(CTX)
	{
		FAIL();
		abandon_step(CTX, page->doc);
		return -1;
	}
	return 0;
}

/* Signature fields, found through the form's field tree (no pages loaded). */
#define MAX_SIGS 256

static int field_is_terminal(fz_context *ctx, pdf_obj *field)
{
	pdf_obj *kids = pdf_dict_get(ctx, field, PDF_NAME(Kids));
	int i, n = pdf_array_len(ctx, kids);
	for (i = 0; i < n; i++)
		if (pdf_dict_get(ctx, pdf_array_get(ctx, kids, i), PDF_NAME(T)))
			return 0;
	return 1;
}

static void collect_sigs(fz_context *ctx, pdf_obj *field, pdf_obj **out, int *n, int depth)
{
	if (depth > 32 || *n >= MAX_SIGS || pdf_mark_obj(ctx, field))
		return;
	fz_try(ctx)
	{
		if (field_is_terminal(ctx, field))
		{
			if (pdf_dict_get_inheritable(ctx, field, PDF_NAME(FT)) == PDF_NAME(Sig))
				out[(*n)++] = field;
		}
		else
		{
			pdf_obj *kids = pdf_dict_get(ctx, field, PDF_NAME(Kids));
			int i, k = pdf_array_len(ctx, kids);
			for (i = 0; i < k; i++)
				collect_sigs(ctx, pdf_array_get(ctx, kids, i), out, n, depth + 1);
		}
	}
	fz_always(ctx)
		pdf_unmark_obj(ctx, field);
	fz_catch(ctx)
		fz_rethrow(ctx);
}

static int find_sigs(fz_context *ctx, pdf_document *doc, pdf_obj **out)
{
	pdf_obj *fields = pdf_dict_getp(ctx, pdf_trailer(ctx, doc), "Root/AcroForm/Fields");
	int i, n = 0, k = pdf_array_len(ctx, fields);
	for (i = 0; i < k; i++)
		collect_sigs(ctx, pdf_array_get(ctx, fields, i), out, &n, 0);
	return n;
}

static int sig_page(fz_context *ctx, pdf_document *doc, pdf_obj *field)
{
	pdf_obj *widget = field;
	pdf_obj *kids = pdf_dict_get(ctx, field, PDF_NAME(Kids));
	if (pdf_array_len(ctx, kids) > 0)
		widget = pdf_array_get(ctx, kids, 0);
	int i, k, n;
	if (pdf_dict_get(ctx, widget, PDF_NAME(P)))
		return pdf_lookup_page_number(ctx, doc, pdf_dict_get(ctx, widget, PDF_NAME(P)));
	/* No /P (MuPDF doesn't write one for new signatures): look in the pages' Annots. */
	n = pdf_count_pages(ctx, doc);
	for (i = 0; i < n; i++)
	{
		pdf_obj *annots = pdf_dict_get(ctx, pdf_lookup_page_obj(ctx, doc, i), PDF_NAME(Annots));
		int m = pdf_array_len(ctx, annots);
		for (k = 0; k < m; k++)
			if (pdf_objcmp(ctx, pdf_array_get(ctx, annots, k), widget) == 0)
				return i;
	}
	return -1;
}

/* Where the signed revision ends: the end of the last byte range. */
static int64_t sig_end(fz_context *ctx, pdf_obj *field)
{
	pdf_obj *br = pdf_dict_getl(ctx, field, PDF_NAME(V), PDF_NAME(ByteRange), NULL);
	int n = pdf_array_len(ctx, br);
	if (n < 2)
		return 0;
	return pdf_to_int64(ctx, pdf_array_get(ctx, br, n - 2)) + pdf_to_int64(ctx, pdf_array_get(ctx, br, n - 1));
}

static int hex_val(int ch)
{
	if (ch >= '0' && ch <= '9') return ch - '0';
	if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
	if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
	return -1;
}

/* A signature is only worth checking when its /ByteRange covers the file from its first byte to the end of the
 * signed revision, leaving out nothing but the signature's own /Contents: [0 a b c], where the bytes from a to b
 * are exactly the hex string <...> that holds this signature. MuPDF hashes whatever the range names, so without
 * this a made-up file could show a valid signature over bytes that aren't the document shown (the visible
 * content sitting in the gap, or before the range). Throws when the range isn't that. */
static void check_byte_range(fz_context *ctx, pdf_document *pdf, pdf_obj *field, const char *contents, size_t clen)
{
	pdf_obj *br = pdf_dict_getl(ctx, field, PDF_NAME(V), PDF_NAME(ByteRange), NULL);
	int64_t o0, l0, o1, l1, gap, size, back, k;
	unsigned char *raw = NULL;
	size_t got, digits = 0, at = 0;
	int hi = -1;
	if (pdf_array_len(ctx, br) != 4)
		fz_throw(ctx, FZ_ERROR_FORMAT, "it doesn't cover the document in one piece around the signature");
	o0 = pdf_to_int64(ctx, pdf_array_get(ctx, br, 0));
	l0 = pdf_to_int64(ctx, pdf_array_get(ctx, br, 1));
	o1 = pdf_to_int64(ctx, pdf_array_get(ctx, br, 2));
	l1 = pdf_to_int64(ctx, pdf_array_get(ctx, br, 3));
	gap = o1 - l0;
	if (o0 != 0 || l0 <= 0 || l1 < 0 || gap < 2 || gap > ((int64_t)1 << 28))
		fz_throw(ctx, FZ_ERROR_FORMAT, "it doesn't cover the document from its start, leaving out only the signature");
	back = fz_tell(ctx, pdf->file);
	fz_var(raw);
	fz_try(ctx)
	{
		fz_seek(ctx, pdf->file, 0, SEEK_END);
		size = fz_tell(ctx, pdf->file);
		if (o1 + l1 > size)
			fz_throw(ctx, FZ_ERROR_FORMAT, "it names more bytes than the file has");
		raw = fz_malloc(ctx, (size_t)gap);
		fz_seek(ctx, pdf->file, l0, SEEK_SET);
		got = fz_read(ctx, pdf->file, raw, (size_t)gap);
		if (got != (size_t)gap || raw[0] != '<' || raw[gap - 1] != '>')
			fz_throw(ctx, FZ_ERROR_FORMAT, "it leaves out more than the signature itself");
		/* What's left out is this signature's /Contents and nothing else: hex digits (white space allowed, as in
		 * any hex string) that give the very bytes being checked. */
		for (k = 1; k < gap - 1; k++)
		{
			int ch = raw[k], v = hex_val(ch);
			if (v < 0)
			{
				if (ch == ' ' || ch == '\n' || ch == '\r' || ch == '\t' || ch == '\f' || ch == 0)
					continue;
				fz_throw(ctx, FZ_ERROR_FORMAT, "it leaves out more than the signature itself");
			}
			digits++;
			if (hi < 0)
				hi = v;
			else
			{
				if (at >= clen || (unsigned char)contents[at] != (unsigned char)(hi << 4 | v))
					fz_throw(ctx, FZ_ERROR_FORMAT, "what it leaves out isn't this signature");
				at++;
				hi = -1;
			}
		}
		if (hi >= 0)
		{
			/* An odd digit count: the last one is the high half of a byte. */
			if (at >= clen || (unsigned char)contents[at] != (unsigned char)(hi << 4))
				fz_throw(ctx, FZ_ERROR_FORMAT, "what it leaves out isn't this signature");
			at++;
		}
		if (at != clen || digits == 0)
			fz_throw(ctx, FZ_ERROR_FORMAT, "what it leaves out isn't this signature");
	}
	fz_always(ctx)
	{
		fz_free(ctx, raw);
		fz_seek(ctx, pdf->file, back, SEEK_SET);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* Whether a lock (a field's /Lock, or a FieldMDP's particulars) locks anything. Only a list of fields to lock with
 * nothing on it doesn't: MuPDF notes one in every signature it makes. Whatever else it says counts as a lock, and so
 * does what can't be made out. (/P: it limits changes to the document as well.) */
static int locks_fields(fz_context *ctx, pdf_obj *how)
{
	pdf_obj *fields = pdf_dict_get(ctx, how, PDF_NAME(Fields));
	return !pdf_name_eq(ctx, pdf_dict_get(ctx, how, PDF_NAME(Action)), PDF_NAME(Include))
		|| !pdf_is_array(ctx, fields) || pdf_array_len(ctx, fields) > 0
		|| pdf_dict_get(ctx, how, PDF_NAME(P)) != NULL;
}

/* What a signature says may be changed after it. *mdp: its DocMDP level when it certifies the document (1 nothing,
 * 2 filling in forms and signing, 3 comments too), else 0. *lock: it locks form fields (FieldMDP, or the field's
 * /Lock). With neither, the signature allows later changes (they're added after it and it stays valid). */
static void sig_limits(fz_context *ctx, pdf_obj *field, pdf_obj *v, int *mdp, int *lock)
{
	pdf_obj *refs = pdf_dict_get(ctx, v, PDF_NAME(Reference));
	pdf_obj *own = pdf_dict_get(ctx, field, PDF_NAME(Lock));
	int i, n = pdf_array_len(ctx, refs);
	*mdp = 0;
	*lock = pdf_is_dict(ctx, own) && locks_fields(ctx, own);
	for (i = 0; i < n; i++)
	{
		pdf_obj *r = pdf_array_get(ctx, refs, i);
		pdf_obj *method = pdf_dict_get(ctx, r, PDF_NAME(TransformMethod));
		if (pdf_name_eq(ctx, method, PDF_NAME(DocMDP)))
		{
			pdf_obj *p = pdf_dict_getl(ctx, r, PDF_NAME(TransformParams), PDF_NAME(P), NULL);
			int level = p ? pdf_to_int(ctx, p) : 2;
			*mdp = level >= 1 && level <= 3 ? level : 2;
		}
		else if (pdf_name_eq(ctx, method, PDF_NAME(FieldMDP)) && locks_fields(ctx, pdf_dict_get(ctx, r, PDF_NAME(TransformParams))))
			*lock = 1;
	}
}

/* ---- Whether what the pages show was changed after a signature: pages added, removed, moved, turned or cropped, their
 * content, or the layers shown. MuPDF's own judgement (pdf_validate_signature) can't say: it counts any added comment,
 * and the field of a second signature, as a change.
 *
 * The file as it was signed (its first bytes, up to the signature's end) and the whole file as it is now are each opened
 * as a document of their own, and what their pages draw with is compared, object by object. Nothing is concluded from
 * what an update lists or where it lies in the file: a file can be made to say anything there.
 *
 * What may differ is listed; everything else counts. That's: comments and form fields (a page's /Annots, the document's
 * /AcroForm), the entries nothing is drawn with (catalog_may_change, page_not_drawn, res_not_drawn), and fonts added to
 * a page's list that nothing on it names. An answer of "same" means the rest was read in both and found equal, in a file
 * that can only be read one way: with a page tree that's as it should be (see shown_walk), the same protection, and
 * nothing in it that sets off a repair. Whatever can't be read, followed or relied on is SIG_UNKNOWN, never "same". */

enum { SIG_SAME, SIG_CHANGED, SIG_UNKNOWN };

/* The first `end` bytes of a file, as a stream. */
typedef struct
{
	fz_stream *chain;
	int64_t at, end;
	unsigned char buffer[16384];
} part_stream;

static int next_part(fz_context *ctx, fz_stream *stm, size_t max)
{
	part_stream *s = stm->state;
	size_t n = sizeof s->buffer;
	(void)max;
	if ((int64_t)n > s->end - s->at)
		n = s->end > s->at ? (size_t)(s->end - s->at) : 0;
	if (n)
	{
		fz_seek(ctx, s->chain, s->at, SEEK_SET);
		n = fz_read(ctx, s->chain, s->buffer, n);
	}
	stm->rp = s->buffer;
	stm->wp = s->buffer + n;
	s->at += (int64_t)n;
	stm->pos = s->at;
	return n ? *stm->rp++ : EOF;
}

static void seek_part(fz_context *ctx, fz_stream *stm, int64_t offset, int whence)
{
	part_stream *s = stm->state;
	(void)ctx;
	if (whence == SEEK_END)
		offset += s->end;
	s->at = offset < 0 ? 0 : offset > s->end ? s->end : offset;
	stm->pos = s->at;
	stm->rp = stm->wp = s->buffer;
}

static void drop_part(fz_context *ctx, void *state)
{
	fz_drop_stream(ctx, ((part_stream *)state)->chain);
	fz_free(ctx, state);
}

/* The first `end` bytes of `doc`'s file, opened on their own. Throws when they don't read as a whole, sound file. */
static pdf_document *open_part(fz_context *ctx, pdf_document *doc, int64_t end)
{
	part_stream *s = fz_malloc_struct(ctx, part_stream);
	fz_stream *stm = NULL;
	pdf_document *part = NULL;
	fz_var(part);
	s->chain = fz_keep_stream(ctx, doc->file);
	s->end = end;
	stm = fz_new_stream(ctx, s, next_part, drop_part);
	stm->seek = seek_part;
	fz_try(ctx)
		part = pdf_open_document_with_stream(ctx, stm);
	fz_always(ctx)
		fz_drop_stream(ctx, stm);
	fz_catch(ctx)
		fz_rethrow(ctx);
	if (part->repair_attempted)
	{
		pdf_drop_document(ctx, part);
		fz_throw(ctx, FZ_ERROR_FORMAT, "damaged file");
	}
	/* From here on a repair is an error: it would mix the file's versions. */
	part->throw_on_repair++;
	/* A password was given for the open document: its key opens this too. Lent (see drop_doc_part). */
	if (part->crypt && !pdf_authenticate_password(ctx, part, "") && doc->crypt)
	{
		pdf_drop_crypt(ctx, part->crypt);
		part->crypt = doc->crypt;
	}
	return part;
}

static void drop_doc_part(fz_context *ctx, pdf_document *doc, pdf_document *part)
{
	if (!part)
		return;
	if (part->crypt == doc->crypt)
		part->crypt = NULL;
	pdf_drop_document(ctx, part);
}

/* A page with what it inherits. All are borrowed from the document, which keeps its objects while it's open. */
typedef struct
{
	pdf_obj *obj, *res, *media, *crop, *rotate;
	int num, up; /* its object, and the branch that lists it */
} shown_page;

typedef struct
{
	pdf_obj *obj;
	int num, up;
	int leaves; /* pages under it */
} shown_branch;

typedef struct
{
	int n, cap;
	shown_page *v;
	shown_branch *branch;
	int branches, branch_cap;
	unsigned char *mark; /* per object: part of the page tree */
	int marks;
	int odd; /* the tree isn't as it should be: another way to read it could find other pages */
} shown_pages;

static void push_shown(fz_context *ctx, shown_page **v, int *n, int *cap, shown_page p)
{
	if (*n == *cap)
	{
		int more = *cap ? *cap * 2 : 64;
		*v = fz_realloc_array(ctx, *v, more, shown_page);
		*cap = more;
	}
	(*v)[(*n)++] = p;
}

static void drop_shown(fz_context *ctx, shown_pages *s)
{
	fz_free(ctx, s->v);
	fz_free(ctx, s->branch);
	fz_free(ctx, s->mark);
}

/* All the pages of `doc`, in order: every one its tree lists.
 *
 * MuPDF reads the tree in more than one way: by /Type, by /Kids, by the /Count of a branch, and up through /Parent for
 * what a page inherits. They agree when each branch is a /Pages with /Kids and the right /Count, each page a /Page
 * without /Kids, and each /Parent the branch that lists it. A tree that isn't so is marked `odd`. */
static void shown_walk(fz_context *ctx, pdf_document *doc, shown_pages *out)
{
	shown_page *todo = NULL, top = { 0 };
	int n = 0, cap = 0;
	fz_var(todo);
	fz_var(n);
	fz_var(cap);
	fz_try(ctx)
	{
		out->marks = pdf_xref_len(ctx, doc);
		out->mark = fz_calloc(ctx, out->marks + 1, 1);
		top.obj = pdf_dict_getp(ctx, pdf_trailer(ctx, doc), "Root/Pages");
		top.up = -1;
		push_shown(ctx, &todo, &n, &cap, top);
		while (n > 0)
		{
			shown_page p = todo[--n];
			pdf_obj *o, *kids = pdf_dict_get(ctx, p.obj, PDF_NAME(Kids));
			pdf_obj *type = pdf_dict_get(ctx, p.obj, PDF_NAME(Type)), *parent = pdf_dict_get(ctx, p.obj, PDF_NAME(Parent));
			p.num = pdf_to_num(ctx, p.obj);
			if (p.num <= 0 || p.num >= out->marks || pdf_is_stream(ctx, p.obj))
				out->odd = 1;
			if (p.up < 0 ? parent != NULL : (!pdf_is_indirect(ctx, parent) || pdf_to_num(ctx, parent) != out->branch[p.up].num))
				out->odd = 1;
			if ((o = pdf_dict_get(ctx, p.obj, PDF_NAME(Resources))) != NULL)
				p.res = o;
			if ((o = pdf_dict_get(ctx, p.obj, PDF_NAME(MediaBox))) != NULL)
				p.media = o;
			if ((o = pdf_dict_get(ctx, p.obj, PDF_NAME(CropBox))) != NULL)
				p.crop = o;
			if ((o = pdf_dict_get(ctx, p.obj, PDF_NAME(Rotate))) != NULL)
				p.rotate = o;
			if (pdf_is_array(ctx, kids))
			{
				shown_branch b = { 0 };
				if (!pdf_name_eq(ctx, type, PDF_NAME(Pages)))
					out->odd = 1;
				/* A branch reached twice (so also one inside itself) isn't a tree. */
				if (p.num > 0 && p.num < out->marks && out->mark[p.num])
					fz_throw(ctx, FZ_ERROR_FORMAT, "page tree that isn't a tree");
				if (p.num > 0 && p.num < out->marks)
					out->mark[p.num] = 1;
				if (out->branches == out->branch_cap)
				{
					int more = out->branch_cap ? out->branch_cap * 2 : 64;
					out->branch = fz_realloc_array(ctx, out->branch, more, shown_branch);
					out->branch_cap = more;
				}
				b.obj = p.obj;
				b.num = p.num;
				b.up = p.up;
				out->branch[out->branches] = b;
				p.up = out->branches++;
				for (int i = pdf_array_len(ctx, kids) - 1; i >= 0; i--)
				{
					shown_page kid = p;
					kid.obj = pdf_array_get(ctx, kids, i);
					push_shown(ctx, &todo, &n, &cap, kid);
				}
				continue;
			}
			if (kids || !pdf_name_eq(ctx, type, PDF_NAME(Page)))
				out->odd = 1;
			if (p.num > 0 && p.num < out->marks)
				out->mark[p.num] = 1;
			if (p.up >= 0)
				out->branch[p.up].leaves++;
			push_shown(ctx, &out->v, &out->n, &out->cap, p);
		}
		/* (A branch comes after the one it's in.) */
		for (int i = out->branches - 1; i >= 0; i--)
		{
			shown_branch *b = &out->branch[i];
			pdf_obj *count = pdf_dict_get(ctx, b->obj, PDF_NAME(Count));
			if (!pdf_is_int(ctx, count) || pdf_to_int64(ctx, count) != b->leaves)
				out->odd = 1;
			if (b->up >= 0)
				out->branch[b->up].leaves += b->leaves;
		}
	}
	fz_always(ctx)
		fz_free(ctx, todo);
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* Every object of `doc` can be come to without setting off a repair, which would make another file of it: MuPDF then
 * takes the last copy of each object there is, listed or not. Comments and form fields aren't compared, but a page
 * that's shown reads them. Throws otherwise. */
static void no_repair_ahead(fz_context *ctx, pdf_document *doc)
{
	int n = pdf_xref_len(ctx, doc);
	/* (Held, so that it isn't read again: its own strings aren't protected, and would come out decrypted.) */
	pdf_obj *protection = pdf_keep_obj(ctx, pdf_resolve_indirect_chain(ctx, pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Encrypt))));
	for (int i = 1; i < n; i++)
	{
		fz_try(ctx)
		{
			if (pdf_object_exists(ctx, doc, i))
				pdf_drop_obj(ctx, pdf_load_object(ctx, doc, i));
		}
		fz_catch(ctx)
			fz_ignore_error(ctx); /* unreadable, here as when it's shown */
		if (doc->repair_attempted)
		{
			pdf_drop_obj(ctx, protection);
			fz_throw(ctx, FZ_ERROR_FORMAT, "a file that needs repair");
		}
		if (i % 20000 == 0)
			pdf_clear_xref(ctx, doc);
	}
	pdf_clear_xref(ctx, doc);
	pdf_drop_obj(ctx, protection);
}

/* A font added to a page's list, by its name there. */
typedef struct
{
	const char *name;
	int page;
} added_font;

typedef struct
{
	pdf_document *was, *now;
	int64_t end; /* where `was` ends in the file */
	shown_pages a, b;
	/* Pairs of objects (one of each document) found standing in the same place: each compared once. */
	fz_hash_table *seen;
	int (*todo)[2];
	int n, cap, met;
	/* Fonts added to a page's list since (the names are the document's). */
	added_font *added;
	int adds, add_cap;
} sig_compare;

static void meet(fz_context *ctx, sig_compare *c, int a, int b)
{
	int key[2];
	key[0] = a;
	key[1] = b;
	if (fz_hash_find(ctx, c->seen, key))
		return;
	if (++c->met > 4 * (c->a.marks + c->b.marks) + 1000)
		fz_throw(ctx, FZ_ERROR_LIMIT, "too much to compare");
	if (c->n == c->cap)
	{
		int cap = c->cap ? c->cap * 2 : 256;
		c->todo = fz_realloc(ctx, c->todo, cap * sizeof *c->todo);
		c->cap = cap;
	}
	c->todo[c->n][0] = a;
	c->todo[c->n++][1] = b;
	fz_hash_insert(ctx, c->seen, key, c);
}

/* Object `num` of `doc`, borrowed; NULL when there's none (a reference to nothing). Throws when it can't be read. */
static pdf_obj *object_of(fz_context *ctx, pdf_document *doc, int num)
{
	pdf_obj *o;
	if (!pdf_object_exists(ctx, doc, num))
		return NULL;
	o = pdf_load_object(ctx, doc, num);
	pdf_drop_obj(ctx, o); /* the document keeps it */
	return pdf_is_null(ctx, o) ? NULL : o;
}

static pdf_obj *direct_of(fz_context *ctx, pdf_document *doc, pdf_obj *o)
{
	for (int i = 0; pdf_is_indirect(ctx, o); i++)
	{
		if (i == 10)
			fz_throw(ctx, FZ_ERROR_FORMAT, "too many indirections");
		o = object_of(ctx, doc, pdf_to_num(ctx, o));
	}
	return pdf_is_null(ctx, o) ? NULL : o;
}

/* `a` (as signed) and `b` (as it is now) say the same. References to objects are put down for later (see meet), so
 * the answer holds once those have been compared too. */
static int same_value(fz_context *ctx, sig_compare *c, pdf_obj *a, pdf_obj *b, int depth)
{
	if (pdf_is_indirect(ctx, a) && pdf_is_indirect(ctx, b))
	{
		meet(ctx, c, pdf_to_num(ctx, a), pdf_to_num(ctx, b));
		return 1;
	}
	if (depth > 200)
		fz_throw(ctx, FZ_ERROR_LIMIT, "nested too deep to compare");
	if ((pdf_is_indirect(ctx, a) && pdf_is_stream(ctx, a)) || (pdf_is_indirect(ctx, b) && pdf_is_stream(ctx, b)))
		return 0;
	a = direct_of(ctx, c->was, a);
	b = direct_of(ctx, c->now, b);
	if (!a || !b)
		return !a && !b;
	if (pdf_is_int(ctx, a) && pdf_is_int(ctx, b))
		return pdf_to_int64(ctx, a) == pdf_to_int64(ctx, b);
	if (pdf_is_number(ctx, a) && pdf_is_number(ctx, b))
		return pdf_to_real(ctx, a) == pdf_to_real(ctx, b);
	if (pdf_is_array(ctx, a) && pdf_is_array(ctx, b))
	{
		int n = pdf_array_len(ctx, a);
		if (n != pdf_array_len(ctx, b))
			return 0;
		for (int i = 0; i < n; i++)
			if (!same_value(ctx, c, pdf_array_get(ctx, a, i), pdf_array_get(ctx, b, i), depth + 1))
				return 0;
		return 1;
	}
	if (pdf_is_dict(ctx, a) && pdf_is_dict(ctx, b))
	{
		int n = pdf_dict_len(ctx, a);
		if (n != pdf_dict_len(ctx, b))
			return 0;
		for (int i = 0; i < n; i++)
		{
			pdf_obj *there = pdf_dict_get(ctx, b, pdf_dict_get_key(ctx, a, i));
			if (!there || !same_value(ctx, c, pdf_dict_get_val(ctx, a, i), there, depth + 1))
				return 0;
		}
		return 1;
	}
	return !pdf_objcmp(ctx, a, b);
}

/* A stream's bytes, as they're in the file, are the same in both. (Its dictionary is compared apart.) */
static int same_stream(fz_context *ctx, sig_compare *c, int a, int b, pdf_obj *da, pdf_obj *db)
{
	pdf_xref_entry *ea = pdf_get_xref_entry(ctx, c->was, a), *eb = pdf_get_xref_entry(ctx, c->now, b);
	int64_t len = pdf_to_int64(ctx, pdf_dict_get(ctx, da, PDF_NAME(Length)));
	fz_buffer *x = NULL, *y = NULL;
	int same = 0;
	/* The very same place in the file, whole inside the signed part: nothing to read. (The generation too: a protected
	 * file's key depends on it. That the protection itself is the same is seen to first, in same_pages.) */
	if (a == b && ea && eb && ea->gen == eb->gen && ea->type == 'n' && eb->type == 'n' && ea->stm_ofs > 0 && ea->stm_ofs == eb->stm_ofs && len > 0 &&
		len == pdf_to_int64(ctx, pdf_dict_get(ctx, db, PDF_NAME(Length))) && len < c->end && ea->stm_ofs + len + 12 <= c->end)
	{
		unsigned char tail[13] = { 0 };
		const unsigned char *t = tail;
		fz_seek(ctx, c->now->file, ea->stm_ofs + len, SEEK_SET);
		fz_read(ctx, c->now->file, tail, 12);
		while (*t == '\r' || *t == '\n' || *t == ' ')
			t++;
		if (!strncmp((const char *)t, "endstream", 9))
			return 1;
	}
	fz_var(x);
	fz_var(y);
	fz_try(ctx)
	{
		x = pdf_load_raw_stream_number(ctx, c->was, a);
		y = pdf_load_raw_stream_number(ctx, c->now, b);
		same = x->len == y->len && !memcmp(x->data, y->data, x->len);
	}
	fz_always(ctx)
	{
		fz_drop_buffer(ctx, x);
		fz_drop_buffer(ctx, y);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
	return same;
}

/* Object `a` of the signed file and `b` of the file now, which stand in the same place, say the same. */
static int same_object(fz_context *ctx, sig_compare *c, int a, int b)
{
	pdf_obj *x, *y;
	int n, stream;
	/* Something drawn that's also part of the page tree: those are compared as pages, which leaves some of it out. */
	if ((a > 0 && a < c->a.marks && c->a.mark[a]) || (b > 0 && b < c->b.marks && c->b.mark[b]))
		fz_throw(ctx, FZ_ERROR_FORMAT, "a page used as something else");
	x = object_of(ctx, c->was, a);
	y = object_of(ctx, c->now, b);
	if (!x || !y)
		return !x && !y;
	stream = pdf_obj_num_is_stream(ctx, c->was, a);
	if (stream != pdf_obj_num_is_stream(ctx, c->now, b))
		return 0;
	if (!stream)
		return same_value(ctx, c, x, y, 0);
	/* A stream's dictionary, but for its length: that's the bytes'. */
	n = pdf_dict_len(ctx, x);
	if (!pdf_is_dict(ctx, y) || n - !!pdf_dict_get(ctx, x, PDF_NAME(Length)) != pdf_dict_len(ctx, y) - !!pdf_dict_get(ctx, y, PDF_NAME(Length)))
		return 0;
	for (int i = 0; i < n; i++)
	{
		pdf_obj *key = pdf_dict_get_key(ctx, x, i), *there;
		if (pdf_name_eq(ctx, key, PDF_NAME(Length)))
			continue;
		there = pdf_dict_get(ctx, y, key);
		if (!there || !same_value(ctx, c, pdf_dict_get_val(ctx, x, i), there, 1))
			return 0;
	}
	return same_stream(ctx, c, a, b, x, y);
}

/* A page's content streams: one, or those of an array. */
static int content_count(fz_context *ctx, pdf_obj *contents)
{
	return pdf_is_array(ctx, contents) ? pdf_array_len(ctx, contents) : contents ? 1 : 0;
}
static pdf_obj *content_at(fz_context *ctx, pdf_obj *contents, int i)
{
	return pdf_is_array(ctx, contents) ? pdf_array_get(ctx, contents, i) : contents;
}

/* A font added to a page's list: kept to be looked for once all is compared (see names_added). */
static void add_font(fz_context *ctx, sig_compare *c, const char *name, int page)
{
	for (int i = 0; i < c->adds; i++)
		if (c->added[i].page == page && !strcmp(c->added[i].name, name))
			return;
	/* (Each is looked for in all that's drawn. A form adds a handful to one list, which all its pages may have.) */
	if (c->adds == c->add_cap)
	{
		int cap = c->add_cap ? c->add_cap * 2 : 64;
		c->added = fz_realloc_array(ctx, c->added, cap, added_font);
		c->add_cap = cap;
	}
	c->added[c->adds].name = name;
	c->added[c->adds++].page = page;
}

/* The fonts of a page's resources. Filling in a form can add some, where the form's defaults (/DR) and the page have
 * one list: as long as nothing on the page names them, it's drawn the same. */
static int same_fonts(fz_context *ctx, sig_compare *c, int page, pdf_obj *a, pdf_obj *b)
{
	a = direct_of(ctx, c->was, a);
	b = direct_of(ctx, c->now, b);
	if ((a && !pdf_is_dict(ctx, a)) || (b && !pdf_is_dict(ctx, b)))
		return same_value(ctx, c, a, b, 0);
	for (int i = 0; i < pdf_dict_len(ctx, a); i++)
	{
		pdf_obj *there = pdf_dict_get(ctx, b, pdf_dict_get_key(ctx, a, i));
		if (!there || !same_value(ctx, c, pdf_dict_get_val(ctx, a, i), there, 0))
			return 0;
	}
	for (int i = 0; i < pdf_dict_len(ctx, b); i++)
		if (!pdf_dict_get(ctx, a, pdf_dict_get_key(ctx, b, i)))
			add_font(ctx, c, pdf_to_name(ctx, pdf_dict_get_key(ctx, b, i)), page);
	return 1;
}

/* Entries of a page's resources that nothing is drawn with. */
static int res_not_drawn(fz_context *ctx, pdf_obj *key)
{
	return pdf_name_eq(ctx, key, PDF_NAME(ProcSet)) || pdf_name_eq(ctx, key, PDF_NAME(Encoding));
}

static int same_resources(fz_context *ctx, sig_compare *c, int page, pdf_obj *a, pdf_obj *b)
{
	a = direct_of(ctx, c->was, a);
	b = direct_of(ctx, c->now, b);
	if ((a && !pdf_is_dict(ctx, a)) || (b && !pdf_is_dict(ctx, b)))
		return same_value(ctx, c, a, b, 0);
	if (!same_fonts(ctx, c, page, pdf_dict_get(ctx, a, PDF_NAME(Font)), pdf_dict_get(ctx, b, PDF_NAME(Font))))
		return 0;
	for (int i = 0; i < pdf_dict_len(ctx, a); i++)
	{
		pdf_obj *key = pdf_dict_get_key(ctx, a, i), *there = pdf_dict_get(ctx, b, key);
		if (pdf_name_eq(ctx, key, PDF_NAME(Font)) || res_not_drawn(ctx, key))
			continue;
		if (!there || !same_value(ctx, c, pdf_dict_get_val(ctx, a, i), there, 0))
			return 0;
	}
	for (int i = 0; i < pdf_dict_len(ctx, b); i++)
	{
		pdf_obj *key = pdf_dict_get_key(ctx, b, i);
		if (!pdf_name_eq(ctx, key, PDF_NAME(Font)) && !res_not_drawn(ctx, key) && !pdf_dict_get(ctx, a, key))
			return 0;
	}
	return 1;
}

/* Entries of a page that aren't what it shows: its place in the document (/Type and /Parent: see shown_walk), notes about
 * it, what's done when it's turned to, and its comments and form fields. (Any other that's changed counts, known or not.) */
static int page_not_drawn(fz_context *ctx, pdf_obj *key)
{
	return pdf_name_eq(ctx, key, PDF_NAME(Annots)) || pdf_name_eq(ctx, key, PDF_NAME(Parent)) || pdf_name_eq(ctx, key, PDF_NAME(Type)) ||
		!strcmp(pdf_to_name(ctx, key), "LastModified") || pdf_name_eq(ctx, key, PDF_NAME(PieceInfo)) || pdf_name_eq(ctx, key, PDF_NAME(Metadata)) ||
		pdf_name_eq(ctx, key, PDF_NAME(StructParents)) || !strcmp(pdf_to_name(ctx, key), "Tabs") || pdf_name_eq(ctx, key, PDF_NAME(Thumb)) ||
		pdf_name_eq(ctx, key, PDF_NAME(AA)) || !strcmp(pdf_to_name(ctx, key), "B");
}

/* Entries of a page that are compared with what it inherits, in same_page. */
static int page_apart(fz_context *ctx, pdf_obj *key)
{
	return pdf_name_eq(ctx, key, PDF_NAME(Contents)) || pdf_name_eq(ctx, key, PDF_NAME(Resources)) || pdf_name_eq(ctx, key, PDF_NAME(MediaBox)) ||
		pdf_name_eq(ctx, key, PDF_NAME(CropBox)) || pdf_name_eq(ctx, key, PDF_NAME(Rotate));
}

static int same_page(fz_context *ctx, sig_compare *c, int page, shown_page *p, shown_page *q)
{
	pdf_obj *a = direct_of(ctx, c->was, p->obj), *b = direct_of(ctx, c->now, q->obj);
	pdf_obj *ca, *cb;
	int n;
	if (!pdf_is_dict(ctx, a) || !pdf_is_dict(ctx, b))
		return !a && !b;
	if ((pdf_to_int(ctx, direct_of(ctx, c->was, p->rotate)) - pdf_to_int(ctx, direct_of(ctx, c->now, q->rotate))) % 360)
		return 0;
	if (!same_value(ctx, c, p->media, q->media, 0))
		return 0;
	/* No crop box is one the size of the page. */
	if (!same_value(ctx, c, p->crop ? p->crop : p->media, q->crop ? q->crop : q->media, 0))
		return 0;
	ca = pdf_dict_get(ctx, a, PDF_NAME(Contents));
	cb = pdf_dict_get(ctx, b, PDF_NAME(Contents));
	n = content_count(ctx, ca);
	if (n != content_count(ctx, cb))
		return 0;
	for (int i = 0; i < n; i++)
		if (!same_value(ctx, c, content_at(ctx, ca, i), content_at(ctx, cb, i), 0))
			return 0;
	if (!same_resources(ctx, c, page, p->res, q->res))
		return 0;
	for (int i = 0; i < pdf_dict_len(ctx, a); i++)
	{
		pdf_obj *key = pdf_dict_get_key(ctx, a, i);
		if (!page_not_drawn(ctx, key) && !page_apart(ctx, key) && !same_value(ctx, c, pdf_dict_get_val(ctx, a, i), pdf_dict_get(ctx, b, key), 0))
			return 0;
	}
	for (int i = 0; i < pdf_dict_len(ctx, b); i++)
	{
		pdf_obj *key = pdf_dict_get_key(ctx, b, i);
		if (!page_not_drawn(ctx, key) && !page_apart(ctx, key) && !pdf_dict_get(ctx, a, key))
			return 0;
	}
	return 1;
}

/* Entries of the document's catalog that may change after a signature: nothing on a page is drawn with them. /AcroForm:
 * the form, which may be filled in. (Any other that's changed counts, known or not.) */
static int catalog_may_change(fz_context *ctx, pdf_obj *key)
{
	static const char *may[] = { "AcroForm", "DSS", "Extensions", "Version", "Metadata", "Perms", "Legal", "Outlines", "PageLabels",
		"Names", "Dests", "OpenAction", "AA", "URI", "PageMode", "PageLayout", "ViewerPreferences", "StructTreeRoot", "MarkInfo", "Lang",
		"PieceInfo", "SpiderInfo", "LastModified", "Threads", "AF", "Collection", "Requirements", "NeedsRendering", "Type" };
	for (size_t i = 0; i < sizeof may / sizeof *may; i++)
		if (!strcmp(pdf_to_name(ctx, key), may[i]))
			return 1;
	return pdf_name_eq(ctx, key, PDF_NAME(Pages)); /* compared page by page */
}

static int same_catalog(fz_context *ctx, sig_compare *c)
{
	pdf_obj *a = direct_of(ctx, c->was, pdf_dict_get(ctx, pdf_trailer(ctx, c->was), PDF_NAME(Root)));
	pdf_obj *b = direct_of(ctx, c->now, pdf_dict_get(ctx, pdf_trailer(ctx, c->now), PDF_NAME(Root)));
	for (int i = 0; i < pdf_dict_len(ctx, a); i++)
	{
		pdf_obj *key = pdf_dict_get_key(ctx, a, i);
		if (!catalog_may_change(ctx, key) && !same_value(ctx, c, pdf_dict_get_val(ctx, a, i), pdf_dict_get(ctx, b, key), 0))
			return 0;
	}
	for (int i = 0; i < pdf_dict_len(ctx, b); i++)
	{
		pdf_obj *key = pdf_dict_get_key(ctx, b, i);
		if (!catalog_may_change(ctx, key) && !pdf_dict_get(ctx, a, key))
			return 0;
	}
	return 1;
}

/* A protected file is read with the same key, by the same rules: /Encrypt, and the first part of /ID, which the key is
 * made with. (Compared first: until then nothing else read from the file can be relied on.) */
static int same_protection(fz_context *ctx, sig_compare *c)
{
	pdf_obj *t = pdf_trailer(ctx, c->was), *u = pdf_trailer(ctx, c->now);
	pdf_obj *a = pdf_dict_get(ctx, t, PDF_NAME(Encrypt)), *b = pdf_dict_get(ctx, u, PDF_NAME(Encrypt));
	if (!a && !b)
		return 1;
	return a && b && same_value(ctx, c, a, b, 0) &&
		same_value(ctx, c, pdf_array_get(ctx, pdf_dict_get(ctx, t, PDF_NAME(ID)), 0), pdf_array_get(ctx, pdf_dict_get(ctx, u, PDF_NAME(ID)), 0), 0);
}

/* `buf` has one of the added names anywhere, read as loosely as can be (inside strings and pictures too). `own`: the
 * font list of the thing it draws, whose fonts come first. `page`: only what was added to that one (-1: to any). */
static int names_added(fz_context *ctx, sig_compare *c, fz_buffer *buf, pdf_obj *own, int page)
{
	for (size_t i = 0; i < buf->len; i++)
	{
		char name[256];
		size_t at = i + 1;
		int got = 0;
		if (buf->data[i] != '/')
			continue;
		while (at < buf->len && got < (int)sizeof name - 1)
		{
			int ch = buf->data[at];
			if (ch == 0 || strchr("\t\n\f\r ()<>[]{}/%", ch))
				break;
			at++;
			/* (#00 isn't one: a name can't hold it.) */
			if (ch == '#' && at + 1 < buf->len && hex_val(buf->data[at]) >= 0 && hex_val(buf->data[at + 1]) >= 0 &&
				(buf->data[at] != '0' || buf->data[at + 1] != '0'))
			{
				ch = hex_val(buf->data[at]) * 16 + hex_val(buf->data[at + 1]);
				at += 2;
			}
			name[got++] = (char)ch;
		}
		name[got] = 0;
		for (int k = 0; k < c->adds; k++)
		{
			/* (Longer than fits here: as much as does decides.) */
			if ((page >= 0 && c->added[k].page != page) || strncmp(c->added[k].name, name, sizeof name - 1))
				continue;
			if (!direct_of(ctx, c->now, pdf_dict_gets(ctx, own, c->added[k].name)))
				return 1;
		}
	}
	return 0;
}

/* What's still to be looked through for the added names: resources, or something drawn with content of its own. */
typedef struct
{
	pdf_obj **v;
	int n, cap;
	unsigned char *seen; /* per object */
	int seens;
} drawn_list;

static void drawn_add(fz_context *ctx, drawn_list *l, pdf_obj *o)
{
	int num = pdf_to_num(ctx, o);
	if (!o)
		return;
	if (num > 0 && num < l->seens)
	{
		if (l->seen[num])
			return;
		l->seen[num] = 1;
	}
	if (l->n == l->cap)
	{
		int cap = l->cap ? l->cap * 2 : 64;
		l->v = fz_realloc_array(ctx, l->v, cap, pdf_obj *);
		l->cap = cap;
	}
	l->v[l->n++] = o;
}

/* `o`, a stream drawn as content, names an added font that `res`, its own resources, don't have. `page`: it's that page's
 * content (-1: a drawing, a pattern, a mask or a letter, which can be on any; each is looked through once). */
static int content_names(fz_context *ctx, sig_compare *c, drawn_list *l, pdf_obj *o, pdf_obj *res, int page)
{
	int num = pdf_to_num(ctx, o), found = 0;
	fz_buffer *buf;
	fz_var(found);
	if (!pdf_is_stream(ctx, o))
		return 0;
	if (page < 0 && num > 0 && num < l->seens)
	{
		if (l->seen[num])
			return 0;
		l->seen[num] = 1;
	}
	buf = pdf_load_stream(ctx, o);
	fz_try(ctx)
		found = names_added(ctx, c, buf, pdf_dict_get(ctx, res, PDF_NAME(Font)), page);
	fz_always(ctx)
		fz_drop_buffer(ctx, buf);
	fz_catch(ctx)
		fz_rethrow(ctx);
	return found;
}

/* The same of a drawing, pattern or mask, whose resources are looked through next. */
static int drawing_names(fz_context *ctx, sig_compare *c, drawn_list *l, pdf_obj *o)
{
	pdf_obj *res = pdf_dict_get(ctx, o, PDF_NAME(Resources));
	int found = content_names(ctx, c, l, o, res, -1);
	drawn_add(ctx, l, res);
	return found;
}

/* The same of the letters of a font that draws them. */
static int letters_name(fz_context *ctx, sig_compare *c, drawn_list *l, pdf_obj *font)
{
	pdf_obj *res = pdf_dict_get(ctx, font, PDF_NAME(Resources)), *letters = pdf_dict_get(ctx, font, PDF_NAME(CharProcs));
	int found = 0;
	for (int i = 0; i < pdf_dict_len(ctx, letters) && !found; i++)
		found = content_names(ctx, c, l, pdf_dict_get_val(ctx, letters, i), res, -1);
	drawn_add(ctx, l, res);
	return found;
}

/* A font added since is named by something the pages draw. MuPDF looks a name up in the resources of what's drawn and
 * then in those of all it's drawn inside of, so an added font can reach every drawing, pattern, mask and letter that
 * names one it doesn't have. */
static int fonts_reach(fz_context *ctx, sig_compare *c)
{
	drawn_list l = { 0 };
	int found = 0;
	fz_var(l);
	fz_var(found);
	if (!c->adds)
		return 0;
	fz_try(ctx)
	{
		l.seens = pdf_xref_len(ctx, c->now);
		l.seen = fz_calloc(ctx, l.seens + 1, 1);
		for (int i = 0; i < c->b.n && !found; i++)
		{
			pdf_obj *contents = pdf_dict_get(ctx, c->b.v[i].obj, PDF_NAME(Contents));
			int adds = 0;
			for (int k = 0; k < c->adds && !adds; k++)
				adds = c->added[k].page == i;
			for (int k = 0; adds && !found && k < content_count(ctx, contents); k++)
				found = content_names(ctx, c, &l, content_at(ctx, contents, k), NULL, i);
			drawn_add(ctx, &l, c->b.v[i].res);
		}
		while (l.n > 0 && !found)
		{
			pdf_obj *res = l.v[--l.n], *d = pdf_dict_get(ctx, res, PDF_NAME(XObject));
			for (int i = 0; i < pdf_dict_len(ctx, d) && !found; i++)
			{
				pdf_obj *o = pdf_dict_get_val(ctx, d, i);
				if (!pdf_name_eq(ctx, pdf_dict_get(ctx, o, PDF_NAME(Subtype)), PDF_NAME(Image)))
					found = drawing_names(ctx, c, &l, o);
			}
			d = pdf_dict_get(ctx, res, PDF_NAME(Pattern));
			for (int i = 0; i < pdf_dict_len(ctx, d) && !found; i++)
				found = drawing_names(ctx, c, &l, pdf_dict_get_val(ctx, d, i));
			d = pdf_dict_get(ctx, res, PDF_NAME(ExtGState));
			for (int i = 0; i < pdf_dict_len(ctx, d) && !found; i++)
			{
				pdf_obj *gs = pdf_dict_get_val(ctx, d, i);
				found = drawing_names(ctx, c, &l, pdf_dict_getl(ctx, gs, PDF_NAME(SMask), PDF_NAME(G), NULL)) ||
					letters_name(ctx, c, &l, pdf_array_get(ctx, pdf_dict_get(ctx, gs, PDF_NAME(Font)), 0));
			}
			d = pdf_dict_get(ctx, res, PDF_NAME(Font));
			for (int i = 0; i < pdf_dict_len(ctx, d) && !found; i++)
				found = letters_name(ctx, c, &l, pdf_dict_get_val(ctx, d, i));
		}
	}
	fz_always(ctx)
	{
		fz_free(ctx, l.v);
		fz_free(ctx, l.seen);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
	return found;
}

static int same_pages(fz_context *ctx, sig_compare *c)
{
	/* (Before anything is compared: how many objects there are says how much there can be to compare; see meet.) */
	shown_walk(ctx, c->was, &c->a);
	shown_walk(ctx, c->now, &c->b);
	if (!same_protection(ctx, c))
		return SIG_CHANGED;
	/* The pages are the same objects, in the same order. (/Count too: it's how many MuPDF, and so Paginaut, shows.) */
	if (c->a.n != c->b.n || pdf_count_pages(ctx, c->was) != pdf_count_pages(ctx, c->now))
		return SIG_CHANGED;
	for (int i = 0; i < c->a.n; i++)
		if (c->a.v[i].num != c->b.v[i].num)
			return SIG_CHANGED;
	/* The layers shown and hidden, the document's own colours, and whatever else it has. */
	if (!same_catalog(ctx, c))
		return SIG_CHANGED;
	for (int i = 0; i < c->a.n; i++)
		if (!same_page(ctx, c, i, &c->a.v[i], &c->b.v[i]))
			return SIG_CHANGED;
	while (c->n > 0)
	{
		int *pair = c->todo[--c->n];
		if (!same_object(ctx, c, pair[0], pair[1]))
			return SIG_CHANGED;
	}
	if (fonts_reach(ctx, c))
		return SIG_CHANGED;
	return c->a.odd || c->b.odd || c->was->repair_attempted || c->now->repair_attempted ? SIG_UNKNOWN : SIG_SAME;
}

/* The file goes on after the first `end` bytes, or was changed since it was opened. */
static int grew_since(fz_context *ctx, pdf_document *doc, int64_t end)
{
	return end <= 0 || doc->file_size != end || doc->num_incremental_sections > 0;
}

/* What the pages show now against what they showed when the file ended at `end`. `*now` is the whole file opened on its
 * own, once for all its signatures (the caller drops it): the open document can hold changes not saved yet. */
static int pages_since(fz_context *ctx, pdf_document *doc, pdf_document **now, int64_t end)
{
	sig_compare c = { 0 };
	int res = SIG_UNKNOWN;
	fz_var(c);
	fz_var(res);
	fz_try(ctx)
	{
		int64_t size;
		if (!doc->file)
			fz_throw(ctx, FZ_ERROR_ARGUMENT, "no file");
		fz_seek(ctx, doc->file, 0, SEEK_END);
		size = fz_tell(ctx, doc->file);
		if (end <= 0 || end > size)
			fz_throw(ctx, FZ_ERROR_FORMAT, "the signature's range isn't in the file");
		if (end == size)
			res = SIG_SAME;
		else
		{
			/* The pages shown would be another reading of the file than this one. */
			if (doc->repair_attempted)
				fz_throw(ctx, FZ_ERROR_FORMAT, "a repaired file");
			if (!*now)
			{
				*now = open_part(ctx, doc, size);
				no_repair_ahead(ctx, *now);
			}
			if ((*now)->repair_attempted)
				fz_throw(ctx, FZ_ERROR_FORMAT, "a file that needs repair");
			c.now = *now;
			c.end = end;
			c.was = open_part(ctx, doc, end);
			c.seen = fz_new_hash_table(ctx, 4096, 2 * sizeof(int), -1, NULL);
			res = same_pages(ctx, &c);
		}
	}
	fz_always(ctx)
	{
		drop_shown(ctx, &c.a);
		drop_shown(ctx, &c.b);
		fz_drop_hash_table(ctx, c.seen);
		fz_free(ctx, c.todo);
		fz_free(ctx, c.added);
		drop_doc_part(ctx, doc, c.was);
	}
	fz_catch(ctx)
	{
		fz_report_error(ctx);
		res = SIG_UNKNOWN;
	}
	return res;
}

/* JSON [{"i","name","page","signed","changed":bool (bytes added after it),
 * "invalidAt": saves ago a change was saved that goes beyond filling in forms and signing, as MuPDF judges it
 * (0: none, -2: couldn't be judged), "pages": whether what the pages show was changed since ("same", "changed", or "unknown" when that can't be told; see pages_since), "mdp" and "lock": what the signature allows after it (see sig_limits),
 * "end" (where the signed revision ends in the file),"reason","location","m" (PDF date),"signer",
 * "sub" (SubFilter)}]. Whether a signature covers its revision whole is checked by fo_sig_data. */
char *fo_sigs_json(fo_ctx *c, fo_doc *d)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	pdf_obj *sigs[MAX_SIGS];
	pdf_document *now = NULL;
	fz_buffer *buf = NULL;
	char *s = NULL;
	if (!pdf)
		return NULL;
	fz_var(buf);
	fz_var(now);
	fz_try(CTX)
	{
		int i, n = find_sigs(CTX, pdf, sigs);
		buf = fz_new_buffer(CTX, 256);
		fz_append_byte(CTX, buf, '[');
		for (i = 0; i < n; i++)
		{
			pdf_obj *f = sigs[i];
			pdf_obj *v = pdf_dict_get_inheritable(CTX, f, PDF_NAME(V));
			int signed_ = pdf_signature_is_signed(CTX, pdf, f);
			int changed = 0, invalid = 0, mdp = 0, lock = 0, pages = SIG_SAME;
			char *name = pdf_load_field_name(CTX, f);
			if (signed_)
			{
				int64_t end = sig_end(CTX, f);
				/* (Not left to MuPDF's judgement below, which can end in an error.) */
				changed = grew_since(CTX, pdf, end);
				fz_try(CTX)
					invalid = pdf_validate_signature(CTX, pdf, f);
				fz_catch(CTX)
					invalid = -2; /* damaged */
				pages = pages_since(CTX, pdf, &now, end);
				if (pages != SIG_SAME)
					changed = 1;
				sig_limits(CTX, f, v, &mdp, &lock);
			}
			if (i)
				fz_append_byte(CTX, buf, ',');
			fz_append_printf(CTX, buf, "{\"i\":%d,\"name\":", i);
			json_str(CTX, buf, name);
			fz_free(CTX, name);
			{
				/* fz_append_printf has no 64-bit integers. */
				char end[32];
				snprintf(end, sizeof end, "%lld", (long long)sig_end(CTX, f));
				fz_append_printf(CTX, buf, ",\"page\":%d,\"signed\":%s,\"changed\":%s,\"pages\":%s,\"invalidAt\":%d,\"mdp\":%d,\"lock\":%s,\"end\":%s,\"reason\":",
					sig_page(CTX, pdf, f), signed_ ? "true" : "false", changed ? "true" : "false", pages == SIG_SAME ? "\"same\"" : pages == SIG_CHANGED ? "\"changed\"" : "\"unknown\"", invalid, mdp, lock ? "true" : "false", end);
			}
			json_str(CTX, buf, pdf_dict_get_text_string(CTX, v, PDF_NAME(Reason)));
			fz_append_string(CTX, buf, ",\"location\":");
			json_str(CTX, buf, pdf_dict_get_text_string(CTX, v, PDF_NAME(Location)));
			fz_append_string(CTX, buf, ",\"m\":");
			json_str(CTX, buf, pdf_dict_get_text_string(CTX, v, PDF_NAME(M)));
			fz_append_string(CTX, buf, ",\"signer\":");
			json_str(CTX, buf, pdf_dict_get_text_string(CTX, v, PDF_NAME(Name)));
			fz_append_string(CTX, buf, ",\"sub\":");
			json_str(CTX, buf, pdf_to_name(CTX, pdf_dict_get(CTX, v, PDF_NAME(SubFilter))));
			fz_append_byte(CTX, buf, '}');
		}
		fz_append_byte(CTX, buf, ']');
		s = buffer_to_string(CTX, buf);
	}
	fz_always(CTX)
	{
		fz_drop_buffer(CTX, buf);
		drop_doc_part(CTX, pdf, now);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

/* 1 when the document has a signed signature field (0 also when that can't be told). */
int fo_has_signature(fo_ctx *c, fo_doc *d)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	pdf_obj *sigs[MAX_SIGS];
	int found = 0;
	if (!pdf)
		return 0;
	fz_var(found);
	fz_try(CTX)
	{
		int n = find_sigs(CTX, pdf, sigs);
		for (int i = 0; i < n && !found; i++)
			found = pdf_signature_is_signed(CTX, pdf, sigs[i]);
	}
	fz_catch(CTX)
		fz_report_error(CTX);
	return found;
}

/* The bytes signature `i` covers and its CMS blob, for checking by the app.
 * Both are freed with fo_free. Returns 0, or -1 (also when the signature doesn't cover its revision of the file
 * whole: see check_byte_range). */
int fo_sig_data(fo_ctx *c, fo_doc *d, int i, unsigned char **data, size_t *len, unsigned char **cms, size_t *cms_len)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	pdf_obj *sigs[MAX_SIGS];
	fz_stream *stm = NULL;
	fz_buffer *buf = NULL;
	char *contents = NULL;
	*data = NULL;
	*cms = NULL;
	if (!pdf)
		return -1;
	fz_var(stm);
	fz_var(buf);
	fz_var(contents);
	fz_try(CTX)
	{
		int n = find_sigs(CTX, pdf, sigs);
		unsigned char *p;
		size_t l;
		if (i < 0 || i >= n || !pdf_signature_is_signed(CTX, pdf, sigs[i]))
			fz_throw(CTX, FZ_ERROR_ARGUMENT, "not a signed signature field");
		*cms_len = pdf_signature_contents(CTX, pdf, sigs[i], &contents);
		check_byte_range(CTX, pdf, sigs[i], contents, *cms_len);
		stm = pdf_signature_hash_bytes(CTX, pdf, sigs[i]);
		/* Read at the size the range gives (no growing and copying as it fills), and handed over as it is: a
		 * copy of everything a signature covers was made here again, per signature (a 900 MB scan: 1.8 GB). */
		{
			int64_t want = sig_end(CTX, sigs[i]);
			buf = fz_read_all(CTX, stm, want > 0 && want < ((int64_t)1 << 31) ? (size_t)want : 1 << 20);
		}
		l = fz_buffer_extract(CTX, buf, &p);
		if (!p)
			p = fz_malloc(CTX, 1);
		*data = p;
		*len = l;
		*cms = (unsigned char *)contents;
		contents = NULL;
	}
	fz_always(CTX)
	{
		fz_drop_stream(CTX, stm);
		fz_drop_buffer(CTX, buf);
		fz_free(CTX, contents);
	}
	fz_catch(CTX)
	{
		fz_free(CTX, *data);
		*data = NULL;
		FAIL();
		return -1;
	}
	return 0;
}

/* ---------------------------------------------------------------- OCR */

/* MuPDF (source/fitz/leptonica-wrap.c): Leptonica, which Tesseract draws its
 * images with, allocates through one global context. MuPDF sets it only while its
 * own OCR runs and refuses a second thread; ours is set once, to a context of its
 * own with no locks and an empty store, which amounts to plain malloc/free and is
 * safe from any number of threads. */
void fz_set_leptonica_mem(fz_context *ctx);

static fz_context *g_lept = NULL;

int fo_ocr_init(void)
{
	if (g_lept)
		return 0;
	g_lept = fz_new_context(NULL, NULL, FZ_STORE_UNLIMITED);
	if (!g_lept)
		return -1;
	fz_try(g_lept)
		fz_set_leptonica_mem(g_lept);
	fz_catch(g_lept)
		return -1;
	return 0;
}

/* Draws everything but text: what's left to read is in pictures or outlines. */
static void nt_fill_text(fz_context *ctx, fz_device *dev, const fz_text *text, fz_matrix ctm, fz_colorspace *cs, const float *color, float alpha, fz_color_params cp) {}
static void nt_stroke_text(fz_context *ctx, fz_device *dev, const fz_text *text, const fz_stroke_state *st, fz_matrix ctm, fz_colorspace *cs, const float *color, float alpha, fz_color_params cp) {}
static void nt_ignore_text(fz_context *ctx, fz_device *dev, const fz_text *text, fz_matrix ctm) {}

static fz_device *new_notext_device(fz_context *ctx, fz_device *target)
{
	fz_device *dev = fz_new_passthrough_device_of_size(ctx, target, sizeof(fz_device));
	dev->fill_text = nt_fill_text;
	dev->stroke_text = nt_stroke_text;
	dev->ignore_text = nt_ignore_text;
	return dev;
}

typedef struct
{
	fz_context *ctx;
	fz_buffer *buf;
	float s;
	int line;
	int words;
	int failed;
	/* How well it read: letters, their summed confidence, and a score that favours sure words. */
	long letters;
	double conf_letters;
	double score;
} ocr_out;

/* Letters and digits in a word (UTF-8: every character outside ASCII counts). */
static int word_letters(const char *t)
{
	int n = 0;
	for (const unsigned char *p = (const unsigned char *)t; *p; p++)
		if ((*p & 0xC0) != 0x80 && (*p >= 0x80 || (*p >= '0' && *p <= '9') || ((*p | 32) >= 'a' && (*p | 32) <= 'z')))
			n++;
	return n;
}

/* Called from C++: no MuPDF exception may escape it. */
static void ocr_word(void *arg, int line, const int lb[4], const int bl[4], const int wb[4], float conf, const char *text)
{
	ocr_out *o = (ocr_out *)arg;
	fz_context *ctx = o->ctx;
	float s = o->s;
	int n;
	if (o->failed)
		return;
	n = word_letters(text);
	/* Only words on level lines count: Tesseract reads some sideways text as vertical lines, which
	 * would place the text layer wrongly (the page is turned instead). */
	if (abs(bl[2] - bl[0]) >= abs(bl[3] - bl[1]))
	{
		o->letters += n;
		o->conf_letters += (double)conf * n;
		o->score += (double)conf * conf / 10000.0 * n;
	}
	/* Only scoring (trying which way up the page reads). */
	if (!o->buf)
		return;
	fz_try(ctx)
	{
		if (line != o->line)
		{
			if (o->line >= 0)
				fz_append_string(ctx, o->buf, "]},");
			o->line = line;
			fz_append_printf(ctx, o->buf, "{\"b\":[%.2f,%.2f,%.2f,%.2f],\"bl\":[%.2f,%.2f,%.2f,%.2f],\"w\":[",
				lb[0] / s, lb[1] / s, lb[2] / s, lb[3] / s, bl[0] / s, bl[1] / s, bl[2] / s, bl[3] / s);
		}
		else
			fz_append_byte(ctx, o->buf, ',');
		fz_append_printf(ctx, o->buf, "[%.2f,%.2f,%.2f,%.2f,%.0f,", wb[0] / s, wb[1] / s, wb[2] / s, wb[3] / s, conf);
		json_str(ctx, o->buf, text);
		fz_append_byte(ctx, o->buf, ']');
		o->words++;
	}
	fz_catch(ctx)
		o->failed = 1;
}

/* A line of recognised text: in the invisible font OCR layers are written in. */
static int ocr_line(fz_context *ctx, fz_stext_line *line)
{
	return line->first_char && line->first_char->font && strstr(fz_font_name(ctx, line->first_char->font), "GlyphLessFont") != NULL;
}

/* Renders what isn't text yet in grey at scale: text drawing is left out, and text
 * the page already has but that isn't drawn (e.g. an earlier OCR layer over a scan)
 * is painted over, except with redo an earlier OCR layer's (to read those words again).
 * *dark counts the pixels darker than mid-grey. NULL if aborted. */
static fz_pixmap *render_untexted(fz_context *ctx, fz_display_list *l, fz_rect b, float scale, fz_cookie *k, size_t *dark, int redo)
{
	fz_pixmap *pix = NULL;
	fz_device *draw = NULL, *dev = NULL;
	fz_stext_page *text = NULL;
	int w, h;
	float bf[4] = { b.x0, b.y0, b.x1, b.y1 };
	fz_var(pix);
	fz_var(draw);
	fz_var(dev);
	fz_var(text);
	fo_render_size(bf, scale, 0, &w, &h);
	if (w < 8 || h < 8)
		fz_throw(ctx, FZ_ERROR_ARGUMENT, "page too small");
	fz_try(ctx)
	{
		fz_matrix m = page_matrix(b, scale, 0);
		fz_stext_options opts = { 0 };
		pix = fz_new_pixmap_with_bbox(ctx, fz_device_gray(ctx), fz_make_irect(0, 0, w, h), NULL, 0);
		fz_clear_pixmap_with_value(ctx, pix, 255);
		draw = fz_new_draw_device(ctx, fz_identity, pix);
		dev = new_notext_device(ctx, draw);
		fz_run_display_list(ctx, l, dev, m, fz_infinite_rect, k);
		fz_close_device(ctx, dev);
		if (k && k->abort)
			break;

		text = fz_new_stext_page_from_display_list(ctx, l, &opts);
		for (fz_stext_block *block = text->first_block; block; block = block->next)
		{
			if (block->type != FZ_STEXT_BLOCK_TEXT)
				continue;
			for (fz_stext_line *line = block->u.t.first_line; line; line = line->next)
			{
				if (redo && ocr_line(ctx, line))
					continue;
				fz_irect r = fz_round_rect(fz_transform_rect(line->bbox, m));
				r.x0 = fz_maxi(r.x0 - 2, 0);
				r.y0 = fz_maxi(r.y0 - 2, 0);
				r.x1 = fz_mini(r.x1 + 2, w);
				r.y1 = fz_mini(r.y1 + 2, h);
				for (int y = r.y0; y < r.y1; y++)
					if (r.x1 > r.x0)
						memset(pix->samples + (size_t)y * pix->stride + r.x0, 255, (size_t)(r.x1 - r.x0));
			}
		}

		*dark = 0;
		for (int y = 0; y < h; y++)
		{
			const unsigned char *p = pix->samples + (size_t)y * pix->stride;
			for (int x = 0; x < w; x++)
				*dark += p[x] < 128;
		}
	}
	fz_always(ctx)
	{
		fz_drop_device(ctx, dev);
		fz_drop_device(ctx, draw);
		fz_drop_stext_page(ctx, text);
	}
	fz_catch(ctx)
	{
		fz_drop_pixmap(ctx, pix);
		fz_rethrow(ctx);
	}
	if (k && k->abort)
	{
		fz_drop_pixmap(ctx, pix);
		return NULL;
	}
	return pix;
}

/* The region (x0, y0, w, h) of a grey pixmap turned clockwise by rot (90, 180 or 270), as a new
 * buffer of *ow x *oh bytes. */
static unsigned char *turn_gray(fz_context *ctx, const fz_pixmap *pix, int x0, int y0, int w, int h, int rot, int *ow, int *oh)
{
	int W = rot == 180 ? w : h, H = rot == 180 ? h : w;
	unsigned char *out = fz_malloc(ctx, (size_t)W * H);
	for (int y = 0; y < h; y++)
	{
		const unsigned char *src = pix->samples + (size_t)(y0 + y) * pix->stride + x0;
		for (int x = 0; x < w; x++)
		{
			int nx, ny;
			if (rot == 90)
				nx = h - 1 - y, ny = x;
			else if (rot == 180)
				nx = w - 1 - x, ny = h - 1 - y;
			else
				nx = y, ny = w - 1 - x;
			out[(size_t)ny * W + nx] = src[x];
		}
	}
	*ow = W;
	*oh = H;
	return out;
}

/* Which way up a page reads (tried when it reads poorly as it is: a sideways or upside-down scan). The middle
 * of the page is read at each quarter turn; returns the clockwise turn (90, 180, 270) that reads clearly
 * better than none, else 0. *rc: 1 aborted, -1 failed. */
static int best_turn(fz_context *ctx, po_tess *t, const fz_pixmap *pix, float scale, fz_cookie *k, int *rc)
{
	int cw = pix->w * 3 / 5, ch = pix->h * 3 / 5, cx = (pix->w - cw) / 2, cy = (pix->h - ch) / 2;
	double upright = 0, best = 0;
	int turn = 0;
	unsigned char *g = NULL;
	fz_var(g);
	*rc = 0;
	fz_try(ctx)
	{
		for (int r = 0; r < 360 && *rc == 0; r += 90)
		{
			ocr_out o = { 0 };
			int w = cw, h = ch, stride = (int)pix->stride;
			const unsigned char *src = pix->samples + (size_t)cy * pix->stride + cx;
			o.ctx = ctx;
			o.s = scale;
			o.line = -1;
			if (r)
			{
				g = turn_gray(ctx, pix, cx, cy, cw, ch, r, &w, &h);
				src = g;
				stride = w;
			}
			*rc = po_tess_recognize(t, src, w, h, stride, (int)(scale * 72 + 0.5f), ocr_word, &o, k ? &k->abort : NULL);
			fz_free(ctx, g);
			g = NULL;
			if (r == 0)
				upright = o.score;
			else if (o.score > best)
				best = o.score, turn = r;
		}
	}
	fz_always(ctx)
		fz_free(ctx, g);
	fz_catch(ctx)
		fz_rethrow(ctx);
	/* A clear win, with a fair number of words read surely. */
	return *rc == 0 && best > upright * 1.5 + 20 ? turn : 0;
}

/* How much of the page is left to read (see render_untexted), in parts per 10,000
 * of its area, from a quick low-resolution render. -1 on error. */
int fo_ocr_ink(fo_ctx *c, fo_list *l, const float bf[4])
{
	fz_pixmap *pix = NULL;
	size_t dark = 0;
	int ink = -1;
	fz_var(pix);
	fz_try(CTX)
	{
		pix = render_untexted(CTX, (fz_display_list *)l, fz_make_rect(bf[0], bf[1], bf[2], bf[3]), 50.0f / 72, NULL, &dark, 0);
		ink = (int)(dark * 10000 / ((size_t)pix->w * pix->h));
	}
	fz_always(CTX)
		fz_drop_pixmap(CTX, pix);
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return ink;
}

/* Recognises a page: renders what isn't text yet (see render_untexted), then runs
 * Tesseract on it; a page that reads poorly is tried turned (see best_turn).
 * JSON {"l":[{"b":[line box],"bl":[baseline x1,y1,x2,y2],"w":[[x0,y0,x1,y1,conf,"text"],...]}],"blank":1?,"rot":r?}
 * in points relative to the page origin, or with rot, to the top-left of the page turned rot degrees
 * clockwise (the way up it reads). *aborted is set when k was aborted. */
char *fo_ocr_page(fo_ctx *c, fo_list *l, const float bf[4], float dpi, po_tess *t, fo_cookie *k, int redo, int *aborted)
{
	fz_pixmap *pix = NULL;
	fz_buffer *buf = NULL;
	unsigned char *turned = NULL;
	char *s = NULL;
	*aborted = 0;
	fz_var(pix);
	fz_var(buf);
	fz_var(turned);
	fz_try(CTX)
	{
		float scale = dpi / 72;
		int w, h, rc, rot = 0;
		size_t dark = 0;
		ocr_out out = { 0 };

		/* Very large pages (posters, drawings) are read at a lower resolution. */
		fo_render_size(bf, scale, 0, &w, &h);
		if ((double)w * h > 40e6)
			scale *= (float)sqrt(40e6 / ((double)w * h));
		pix = render_untexted(CTX, (fz_display_list *)l, fz_make_rect(bf[0], bf[1], bf[2], bf[3]), scale, (fz_cookie *)k, &dark, redo);
		if (!pix)
		{
			*aborted = 1;
			break;
		}

		buf = fz_new_buffer(CTX, 4096);
		fz_append_string(CTX, buf, "{\"l\":[");

		/* Nothing (or only specks) left: no need to wake Tesseract. */
		if (dark < (size_t)pix->w * pix->h / 5000)
		{
			fz_append_string(CTX, buf, "],\"blank\":1}");
			s = buffer_to_string(CTX, buf);
			break;
		}

		out.ctx = CTX;
		out.buf = buf;
		out.s = scale;
		out.line = -1;
		rc = po_tess_recognize(t, pix->samples, pix->w, pix->h, (int)pix->stride, (int)(scale * 72 + 0.5f), ocr_word, &out,
			k ? &((fz_cookie *)k)->abort : NULL);
		if (rc == 1)
		{
			*aborted = 1;
			break;
		}
		if (rc < 0 || out.failed)
			fz_throw(CTX, FZ_ERROR_LIBRARY, "text recognition failed");

		/* Read poorly (few letters, or unsure of them): maybe it's sideways or upside down. */
		if (out.letters < 20 || out.conf_letters < 70.0 * out.letters)
		{
			rot = best_turn(CTX, t, pix, scale, (fz_cookie *)k, &rc);
			if (rc == 1)
			{
				*aborted = 1;
				break;
			}
			if (rc < 0)
				fz_throw(CTX, FZ_ERROR_LIBRARY, "text recognition failed");
		}
		if (rot)
		{
			int tw, th;
			ocr_out again = { 0 };
			turned = turn_gray(CTX, pix, 0, 0, pix->w, pix->h, rot, &tw, &th);
			fz_drop_buffer(CTX, buf);
			buf = NULL;
			buf = fz_new_buffer(CTX, 4096);
			fz_append_string(CTX, buf, "{\"l\":[");
			again.ctx = CTX;
			again.buf = buf;
			again.s = scale;
			again.line = -1;
			rc = po_tess_recognize(t, turned, tw, th, tw, (int)(scale * 72 + 0.5f), ocr_word, &again, k ? &((fz_cookie *)k)->abort : NULL);
			if (rc == 1)
			{
				*aborted = 1;
				break;
			}
			if (rc < 0 || again.failed)
				fz_throw(CTX, FZ_ERROR_LIBRARY, "text recognition failed");
			out = again;
		}
		if (out.line >= 0)
			fz_append_string(CTX, buf, "]}");
		fz_append_string(CTX, buf, "]");
		if (rot)
			fz_append_printf(CTX, buf, ",\"rot\":%d", rot);
		fz_append_string(CTX, buf, "}");
		s = buffer_to_string(CTX, buf);
	}
	fz_always(CTX)
	{
		fz_drop_pixmap(CTX, pix);
		fz_drop_buffer(CTX, buf);
		fz_free(CTX, turned);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

/* The invisible font of recognised text (as Tesseract and MuPDF write it): every
 * character is one blank glyph half an em wide, and ToUnicode maps each code
 * straight to the character it stands for. */
static const char glyphless_cidtogid[] =
"\x78\x9c\xec\xc2\x01\x09\x00\x00\x00\x02\xa0\xfa\x7f\xba\x21\x89"
	"\xa6\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
	"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
	"\x80\x7b\x03\x00\x00\xff\xff\xec\xc2\x01\x0d\x00\x00\x00\xc2\x20"
	"\xdf\xbf\xb4\x45\x18\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
	"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
	"\x00\x00\x00\x00\x00\xeb\x00\x00\x00\xff\xff\xec\xc2\x01\x0d\x00"
	"\x00\x00\xc2\x20\xdf\xbf\xb4\x45\x18\x00\x00\x00\x00\x00\x00\x00"
	"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
	"\x00\x00\x00\x00\x00\x00\x00\x00\x00\xeb\x00\x00\x00\xff\xff\xed"
	"\xc2\x01\x0d\x00\x00\x00\xc2\x20\xdf\xbf\xb4\x45\x18\x00\x00\x00"
	"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
	"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\xeb\x00\xff"
	"\x00\x10";

static const char glyphless_ttf[] =
"\x00\x01\x00\x00\x00\x0a\x00\x80\x00\x03\x00\x20\x4f\x53\x2f\x32"
	"\x56\xde\xc8\x94\x00\x00\x01\x28\x00\x00\x00\x60\x63\x6d\x61\x70"
	"\x00\x0a\x00\x34\x00\x00\x01\x90\x00\x00\x00\x1e\x67\x6c\x79\x66"
	"\x15\x22\x41\x24\x00\x00\x01\xb8\x00\x00\x00\x18\x68\x65\x61\x64"
	"\x0b\x78\xf1\x65\x00\x00\x00\xac\x00\x00\x00\x36\x68\x68\x65\x61"
	"\x0c\x02\x04\x02\x00\x00\x00\xe4\x00\x00\x00\x24\x68\x6d\x74\x78"
	"\x04\x00\x00\x00\x00\x00\x01\x88\x00\x00\x00\x08\x6c\x6f\x63\x61"
	"\x00\x0c\x00\x00\x00\x00\x01\xb0\x00\x00\x00\x06\x6d\x61\x78\x70"
	"\x00\x04\x00\x05\x00\x00\x01\x08\x00\x00\x00\x20\x6e\x61\x6d\x65"
	"\xf2\xeb\x16\xda\x00\x00\x01\xd0\x00\x00\x00\x4b\x70\x6f\x73\x74"
	"\x00\x01\x00\x01\x00\x00\x02\x1c\x00\x00\x00\x20\x00\x01\x00\x00"
	"\x00\x01\x00\x00\xb0\x94\x71\x10\x5f\x0f\x3c\xf5\x04\x07\x08\x00"
	"\x00\x00\x00\x00\xcf\x9a\xfc\x6e\x00\x00\x00\x00\xd4\xc3\xa7\xf2"
	"\x00\x00\x00\x00\x04\x00\x08\x00\x00\x00\x00\x10\x00\x02\x00\x00"
	"\x00\x00\x00\x00\x00\x01\x00\x00\x08\x00\xff\xff\x00\x00\x04\x00"
	"\x00\x00\x00\x00\x04\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00\x00"
	"\x00\x00\x00\x00\x00\x00\x00\x02\x00\x01\x00\x00\x00\x02\x00\x04"
	"\x00\x01\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00\x00"
	"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x03\x00\x00\x01\x90\x00\x05"
	"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
	"\x00\x00\x00\x00\x00\x00\x00\x00\x05\x00\x01\x00\x01\x00\x00\x00"
	"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
	"\x00\x00\x47\x4f\x4f\x47\x00\x40\x00\x00\x00\x00\x00\x01\xff\xff"
	"\x00\x00\x00\x01\x00\x01\x80\x00\x00\x00\x00\x00\x00\x00\x00\x00"
	"\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x04\x00\x00\x00"
	"\x00\x00\x00\x02\x00\x01\x00\x00\x00\x00\x00\x14\x00\x03\x00\x00"
	"\x00\x00\x00\x14\x00\x06\x00\x0a\x00\x00\x00\x00\x00\x00\x00\x00"
	"\x00\x00\x00\x00\x00\x0c\x00\x00\x00\x01\x00\x00\x00\x00\x04\x00"
	"\x08\x00\x00\x03\x00\x00\x31\x21\x11\x21\x04\x00\xfc\x00\x08\x00"
	"\x00\x00\x00\x03\x00\x2a\x00\x00\x00\x03\x00\x00\x00\x05\x00\x16"
	"\x00\x00\x00\x01\x00\x00\x00\x00\x00\x05\x00\x0b\x00\x16\x00\x03"
	"\x00\x01\x04\x09\x00\x05\x00\x16\x00\x00\x00\x56\x00\x65\x00\x72"
	"\x00\x73\x00\x69\x00\x6f\x00\x6e\x00\x20\x00\x31\x00\x2e\x00\x30"
	"\x56\x65\x72\x73\x69\x6f\x6e\x20\x31\x2e\x30\x00\x00\x01\x00\x00"
	"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00"
	"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00";

static const char glyphless_tounicode[] =
	"/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
	"/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
	"/CMapName /Adobe-Identity-UCS def\n/CMapType 2 def\n"
	"1 begincodespacerange\n<0000> <FFFF>\nendcodespacerange\n"
	"1 beginbfrange\n<0000> <FFFF> <0000>\nendbfrange\n"
	"endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";

static pdf_obj *add_stream_bytes(fz_context *ctx, pdf_document *doc, const char *data, size_t len, pdf_obj *dict, int compressed)
{
	fz_buffer *b = fz_new_buffer_from_copied_data(ctx, (const unsigned char *)data, len);
	pdf_obj *ref = NULL;
	fz_try(ctx)
		ref = pdf_add_stream(ctx, doc, b, dict, compressed);
	fz_always(ctx)
		fz_drop_buffer(ctx, b);
	fz_catch(ctx)
		fz_rethrow(ctx);
	return ref;
}

static pdf_obj *add_glyphless_font(fz_context *ctx, pdf_document *doc)
{
	pdf_obj *d = NULL, *map = NULL, *file = NULL, *uni = NULL, *desc = NULL, *cid = NULL, *font = NULL, *arr;
	fz_var(d);
	fz_var(map);
	fz_var(file);
	fz_var(uni);
	fz_var(desc);
	fz_var(cid);
	fz_try(ctx)
	{
		d = pdf_new_dict(ctx, doc, 1);
		pdf_dict_put(ctx, d, PDF_NAME(Filter), PDF_NAME(FlateDecode));
		map = add_stream_bytes(ctx, doc, glyphless_cidtogid, sizeof glyphless_cidtogid - 1, d, 1);
		pdf_drop_obj(ctx, d);
		d = pdf_new_dict(ctx, doc, 1);
		pdf_dict_put_int(ctx, d, PDF_NAME(Length1), sizeof glyphless_ttf - 1);
		file = add_stream_bytes(ctx, doc, glyphless_ttf, sizeof glyphless_ttf - 1, d, 0);
		uni = add_stream_bytes(ctx, doc, glyphless_tounicode, sizeof glyphless_tounicode - 1, NULL, 0);

		desc = pdf_add_new_dict(ctx, doc, 10);
		pdf_dict_put(ctx, desc, PDF_NAME(Type), PDF_NAME(FontDescriptor));
		pdf_dict_put_name(ctx, desc, PDF_NAME(FontName), "GlyphLessFont");
		pdf_dict_put_int(ctx, desc, PDF_NAME(Flags), 5);
		pdf_dict_put_rect(ctx, desc, PDF_NAME(FontBBox), fz_make_rect(0, 0, 500, 1000));
		pdf_dict_put_int(ctx, desc, PDF_NAME(ItalicAngle), 0);
		pdf_dict_put_int(ctx, desc, PDF_NAME(Ascent), 1000);
		pdf_dict_put_int(ctx, desc, PDF_NAME(Descent), -1);
		pdf_dict_put_int(ctx, desc, PDF_NAME(CapHeight), 1000);
		pdf_dict_put_int(ctx, desc, PDF_NAME(StemV), 80);
		pdf_dict_put(ctx, desc, PDF_NAME(FontFile2), file);

		cid = pdf_add_new_dict(ctx, doc, 8);
		pdf_dict_put(ctx, cid, PDF_NAME(Type), PDF_NAME(Font));
		pdf_dict_put(ctx, cid, PDF_NAME(Subtype), PDF_NAME(CIDFontType2));
		pdf_dict_put_name(ctx, cid, PDF_NAME(BaseFont), "GlyphLessFont");
		{
			pdf_obj *info = pdf_dict_put_dict(ctx, cid, PDF_NAME(CIDSystemInfo), 3);
			pdf_dict_put_string(ctx, info, PDF_NAME(Registry), "Adobe", 5);
			pdf_dict_put_string(ctx, info, PDF_NAME(Ordering), "Identity", 8);
			pdf_dict_put_int(ctx, info, PDF_NAME(Supplement), 0);
		}
		pdf_dict_put(ctx, cid, PDF_NAME(FontDescriptor), desc);
		pdf_dict_put(ctx, cid, PDF_NAME(CIDToGIDMap), map);
		pdf_dict_put_int(ctx, cid, PDF_NAME(DW), 500);

		font = pdf_add_new_dict(ctx, doc, 6);
		pdf_dict_put(ctx, font, PDF_NAME(Type), PDF_NAME(Font));
		pdf_dict_put(ctx, font, PDF_NAME(Subtype), PDF_NAME(Type0));
		pdf_dict_put_name(ctx, font, PDF_NAME(BaseFont), "GlyphLessFont");
		pdf_dict_put(ctx, font, PDF_NAME(Encoding), PDF_NAME(Identity_H));
		arr = pdf_dict_put_array(ctx, font, PDF_NAME(DescendantFonts), 1);
		pdf_array_push(ctx, arr, cid);
		pdf_dict_put(ctx, font, PDF_NAME(ToUnicode), uni);
	}
	fz_always(ctx)
	{
		pdf_drop_obj(ctx, d);
		pdf_drop_obj(ctx, map);
		pdf_drop_obj(ctx, file);
		pdf_drop_obj(ctx, uni);
		pdf_drop_obj(ctx, desc);
		pdf_drop_obj(ctx, cid);
	}
	fz_catch(ctx)
	{
		pdf_drop_obj(ctx, font);
		fz_rethrow(ctx);
	}
	return font;
}

static int is_ocr_stream(fz_context *ctx, pdf_obj *o)
{
	return pdf_to_bool(ctx, pdf_dict_gets(ctx, o, "PaginautOCR"));
}

/* Taking out a layer that a rewrite wrote into the page's content: only invisible text in the layer's own font
 * (PgnOCR), since a scan can come with hidden text of its own. The sanitize filter's text callback isn't told the
 * font, so its Tf, q and Q are followed on the way in. */
#ifdef _MSC_VER
#define PO_THREAD __declspec(thread)
#else
#define PO_THREAD __thread
#endif
typedef struct
{
	pdf_sanitize_filter_options opts;
	int count;
	int ours; /* the font in use is the layer's */
	int depth;
	unsigned char saved[256];
	void (*op_Tf)(fz_context *ctx, pdf_processor *proc, const char *name, pdf_font_desc *font, float size);
	void (*op_q)(fz_context *ctx, pdf_processor *proc);
	void (*op_Q)(fz_context *ctx, pdf_processor *proc);
} ocr_drop;
/* The one at work on this thread (the filter's functions get no pointer of ours). */
static PO_THREAD ocr_drop *g_ocr_drop;

static void ocr_drop_Tf(fz_context *ctx, pdf_processor *proc, const char *name, pdf_font_desc *font, float size)
{
	g_ocr_drop->ours = name && !strcmp(name, "PgnOCR");
	g_ocr_drop->op_Tf(ctx, proc, name, font, size);
}

static void ocr_drop_q(fz_context *ctx, pdf_processor *proc)
{
	ocr_drop *o = g_ocr_drop;
	if (o->depth < (int)sizeof o->saved)
		o->saved[o->depth] = (unsigned char)o->ours;
	o->depth++;
	o->op_q(ctx, proc);
}

static void ocr_drop_Q(fz_context *ctx, pdf_processor *proc)
{
	ocr_drop *o = g_ocr_drop;
	if (o->depth > 0 && --o->depth < (int)sizeof o->saved)
		o->ours = o->saved[o->depth];
	o->op_Q(ctx, proc);
}

static int drop_ocr_text(fz_context *ctx, void *opaque, int *ucsbuf, int ucslen, fz_matrix trm, fz_matrix ctm, fz_rect bbox, int tr, float ca, float CA)
{
	ocr_drop *o = opaque;
	return o->ours && drop_invisible_text(ctx, &o->count, ucsbuf, ucslen, trm, ctm, bbox, tr, ca, CA);
}

static pdf_processor *ocr_drop_filter(fz_context *ctx, pdf_document *doc, pdf_processor *chain, int struct_parents, fz_matrix transform, pdf_filter_options *options, void *opaque)
{
	ocr_drop *o = opaque;
	pdf_processor *p = pdf_new_sanitize_filter(ctx, doc, chain, struct_parents, transform, options, &o->opts);
	o->ours = o->depth = 0;
	o->op_Tf = p->op_Tf, p->op_Tf = ocr_drop_Tf;
	o->op_q = p->op_q, p->op_q = ocr_drop_q;
	o->op_Q = p->op_Q, p->op_Q = ocr_drop_Q;
	return p;
}

/* The page carries recognised text: in streams of its own, or written into the page's content by a later
 * rewrite (see stamps_aside). */
static int page_has_ocr(fz_context *ctx, pdf_obj *pobj)
{
	pdf_obj *contents = pdf_dict_get(ctx, pobj, PDF_NAME(Contents));
	if (pdf_to_bool(ctx, pdf_dict_gets(ctx, pobj, "PaginautOCRMerged")))
		return 1;
	for (int i = 0; i < pdf_array_len(ctx, contents); i++)
		if (is_ocr_stream(ctx, pdf_array_get(ctx, contents, i)))
			return 1;
	return 0;
}

static pdf_obj *add_ocr_stream(fz_context *ctx, pdf_document *doc, fz_buffer *b)
{
	pdf_obj *d = pdf_new_dict(ctx, doc, 1);
	pdf_obj *ref = NULL;
	fz_try(ctx)
	{
		pdf_dict_puts_drop(ctx, d, "PaginautOCR", PDF_TRUE);
		ref = pdf_add_stream(ctx, doc, b, d, 0);
	}
	fz_always(ctx)
		pdf_drop_obj(ctx, d);
	fz_catch(ctx)
		fz_rethrow(ctx);
	return ref;
}

int fo_ocr_apply(fo_ctx *c, fo_page *p, const char *content, size_t len, int *font_num)
{
	pdf_page *page = pdf_page_from_fz_page(CTX, (fz_page *)p);
	pdf_obj *font = NULL, *pre = NULL, *post = NULL;
	fz_buffer *b = NULL;
	if (!page)
	{
		snprintf(c->err, sizeof c->err, "not a PDF page");
		return -1;
	}
	fz_var(font);
	fz_var(pre);
	fz_var(post);
	fz_var(b);
	fz_try(CTX)
	{
		pdf_document *doc = page->doc;
		pdf_obj *pobj = page->obj;
		pdf_obj *contents = pdf_dict_get(CTX, pobj, PDF_NAME(Contents));
		pdf_obj *arr, *res, *fonts;
		fz_matrix ctm, inv;

		/* Removing: drop every layer added earlier. */
		if (len == 0)
		{
			for (int i = pdf_array_len(CTX, contents) - 1; i >= 0; i--)
				if (is_ocr_stream(CTX, pdf_array_get(CTX, contents, i)))
					pdf_array_delete(CTX, contents, i);
			/* A layer that a redaction or an edit wrote into the page's own content has no stream to drop: its
			 * text is taken out of the content (see ocr_drop). */
			if (pdf_to_bool(CTX, pdf_dict_gets(CTX, pobj, "PaginautOCRMerged")))
			{
				ocr_drop drop = { 0 };
				pdf_filter_factory filters[2] = { { ocr_drop_filter, &drop }, { NULL, NULL } };
				pdf_filter_options fopts = { 0 };
				pdf_obj *saved;
				drop.opts.opaque = &drop;
				drop.opts.text_filter = drop_ocr_text;
				fopts.recurse = 0;
				fopts.instance_forms = 1;
				fopts.filters = filters;
				saved = stamps_aside(CTX, page);
				g_ocr_drop = &drop;
				fz_try(CTX)
				{
					pdf_filter_page_contents(CTX, doc, page, &fopts);
					stamps_back(CTX, page, saved);
				}
				fz_always(CTX)
				{
					g_ocr_drop = NULL;
					pdf_drop_obj(CTX, saved);
				}
				fz_catch(CTX)
					fz_rethrow(CTX);
				pdf_dict_dels(CTX, pobj, "PaginautOCRMerged");
			}
			break;
		}

		/* Adding: a new layer next to any earlier ones (each run reads only what
		 * isn't text yet, so layers never cover the same words). */
		if (pdf_is_array(CTX, contents))
			arr = contents;
		else
		{
			arr = pdf_new_array(CTX, doc, 3);
			if (contents)
				pdf_array_push(CTX, arr, contents);
			pdf_dict_put_drop(CTX, pobj, PDF_NAME(Contents), arr);
		}

		if (*font_num > 0)
			font = pdf_new_indirect(CTX, doc, *font_num, 0);
		else
		{
			font = add_glyphless_font(CTX, doc);
			*font_num = pdf_to_num(CTX, font);
		}
		res = pdf_dict_get(CTX, pobj, PDF_NAME(Resources));
		if (!res)
		{
			pdf_obj *inherited = pdf_dict_get_inheritable(CTX, pobj, PDF_NAME(Resources));
			res = inherited ? pdf_copy_dict(CTX, inherited) : pdf_new_dict(CTX, doc, 1);
			pdf_dict_put_drop(CTX, pobj, PDF_NAME(Resources), res);
		}
		fonts = pdf_dict_get(CTX, res, PDF_NAME(Font));
		if (!fonts)
			fonts = pdf_dict_put_dict(CTX, res, PDF_NAME(Font), 1);
		pdf_dict_puts(CTX, fonts, "PgnOCR", font);

		/* The page's own content runs inside q â€¦ Q, so whatever state it leaves
		 * behind can't move the text. The text is in page space as shown (origin
		 * top-left, y down); the matrix takes it back to the PDF's own space. */
		pdf_page_transform(CTX, page, NULL, &ctm);
		inv = fz_invert_matrix(ctm);
		b = fz_new_buffer_from_copied_data(CTX, (const unsigned char *)"q\n", 2);
		pre = add_ocr_stream(CTX, doc, b);
		fz_drop_buffer(CTX, b);
		b = NULL;
		b = fz_new_buffer(CTX, len + 128);
		fz_append_printf(CTX, b, "Q\nq\n%g %g %g %g %g %g cm\n", inv.a, inv.b, inv.c, inv.d, inv.e, inv.f);
		fz_append_data(CTX, b, content, len);
		fz_append_string(CTX, b, "\nQ\n");
		post = add_ocr_stream(CTX, doc, b);
		pdf_array_insert(CTX, arr, pre, 0);
		pdf_array_push(CTX, arr, post);
	}
	fz_always(CTX)
	{
		pdf_drop_obj(CTX, font);
		pdf_drop_obj(CTX, pre);
		pdf_drop_obj(CTX, post);
		fz_drop_buffer(CTX, b);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}

/* Pages carrying a text layer made by fo_ocr_apply, read from the page objects (no page is loaded). */
int fo_ocr_layer_count(fo_ctx *c, fo_doc *d)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	int n = 0;
	if (!pdf)
		return 0;
	fz_try(CTX)
	{
		int count = pdf_count_pages(CTX, pdf);
		for (int i = 0; i < count; i++)
		{
			if (page_has_ocr(CTX, pdf_lookup_page_obj(CTX, pdf, i)))
				n++;
		}
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return n;
}

/* 1 if the page carries a text layer made by fo_ocr_apply. */
int fo_ocr_has_layer(fo_ctx *c, fo_page *p)
{
	pdf_page *page = pdf_page_from_fz_page(CTX, (fz_page *)p);
	int found = 0;
	if (!page)
		return 0;
	fz_try(CTX)
	{
		found = page_has_ocr(CTX, page->obj);
	}
	fz_catch(CTX)
		return 0;
	return found;
}

/* ---------------------------------------------------------------- compare: words and zip entries */

static int word_break(int c) { return c <= 32 || c == 0xa0 || c == 0x2002 || c == 0x2003 || c == 0x2009 || c == 0x200b || c == 0x3000; }

static void words_of_blocks(fz_context *ctx, fz_buffer *buf, fz_buffer *w, fz_stext_block *block, const float o[4], int *n)
{
	for (; block; block = block->next)
	{
		if (block->type == FZ_STEXT_BLOCK_STRUCT && block->u.s.down)
		{
			words_of_blocks(ctx, buf, w, block->u.s.down->first_block, o, n);
			continue;
		}
		if (block->type != FZ_STEXT_BLOCK_TEXT)
			continue;
		int first_in_block = 1;
		for (fz_stext_line *line = block->u.t.first_line; line; line = line->next)
		{
			int first_in_line = 1;
			float line_size = 0, base = 0;
			fz_stext_char *ch;
			/* The line's text size and baseline, from its largest characters. */
			for (ch = line->first_char; ch; ch = ch->next)
				if (ch->size > line_size)
					line_size = ch->size, base = ch->origin.y;
			ch = line->first_char;
			while (ch)
			{
				fz_rect r = fz_empty_rect;
				fz_stext_char *last = NULL;
				float size = 0;
				while (ch && word_break(ch->c))
					ch = ch->next;
				if (!ch)
					break;
				fz_clear_buffer(ctx, w);
				for (; ch && !word_break(ch->c); ch = ch->next)
				{
					/* A change of size inside a word starts another: "short.¹" is "short." and a footnote's number. */
					if (last && (ch->size < last->size * 0.75f || ch->size > last->size * 1.33f))
						break;
					fz_append_rune(ctx, w, ch->c);
					r = fz_union_rect(r, fz_rect_from_quad(ch->quad));
					if (ch->size > size)
						size = ch->size;
					last = ch;
				}
				fz_terminate_buffer(ctx, w);
				/* flags: 1 first word of a block, 2 first of a line, 4 the line's last word ended by a hyphen
				 * that joins it to the next line's first word, 8 small and raised (a footnote's number). */
				int f = (first_in_block ? 1 : 0) | (first_in_line ? 2 : 0);
				if (!ch && last && (line->flags & FZ_STEXT_LINE_FLAGS_JOINED) && fz_is_unicode_hyphen(last->c))
					f |= 4;
				if (size < line_size * 0.8f && last && last->origin.y < base - line_size * 0.15f)
					f |= 8;
				if ((*n)++)
					fz_append_byte(ctx, buf, ',');
				fz_append_byte(ctx, buf, '[');
				json_str(ctx, buf, (const char *)w->data);
				fz_append_printf(ctx, buf, ",%.1f,%.1f,%.1f,%.1f,%d]", r.x0 - o[0], r.y0 - o[1], r.x1 - o[0], r.y1 - o[1], f);
				first_in_block = first_in_line = 0;
			}
		}
	}
}

char *fo_text_words_json(fo_ctx *c, fo_text *t, const float b[4])
{
	fz_buffer *buf = NULL, *w = NULL;
	char *s = NULL;
	fz_var(buf);
	fz_var(w);
	fz_try(CTX)
	{
		int n = 0;
		buf = fz_new_buffer(CTX, 8192);
		w = fz_new_buffer(CTX, 64);
		fz_append_byte(CTX, buf, '[');
		words_of_blocks(CTX, buf, w, ((fz_stext_page *)t)->first_block, b, &n);
		fz_append_byte(CTX, buf, ']');
		s = buffer_to_string(CTX, buf);
	}
	fz_always(CTX)
	{
		fz_drop_buffer(CTX, buf);
		fz_drop_buffer(CTX, w);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

/* The names of a zip archive's entries, one per line. */
int fo_zip_list(fo_ctx *c, const char *path, unsigned char **data, size_t *len)
{
	fz_archive *zip = NULL;
	fz_buffer *buf = NULL;
	char *p = NULL;
	int i, n;
	*data = NULL;
	*len = 0;
	fz_var(zip);
	fz_var(buf);
	fz_var(p);
	fz_try(CTX)
	{
		p = os_path(CTX, path);
		zip = open_archive_at(CTX, p);
		buf = fz_new_buffer(CTX, 4096);
		n = fz_count_archive_entries(CTX, zip);
		for (i = 0; i < n; i++)
		{
			const char *name = fz_list_archive_entry(CTX, zip, i);
			if (!name)
				continue;
			fz_append_string(CTX, buf, name);
			fz_append_byte(CTX, buf, 10);
		}
		*len = buf->len;
		*data = fz_malloc(CTX, buf->len ? buf->len : 1);
		memcpy(*data, buf->data, buf->len);
	}
	fz_always(CTX)
	{
		fz_drop_buffer(CTX, buf);
		fz_drop_archive(CTX, zip);
		fz_free(CTX, p);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}

int fo_zip_read(fo_ctx *c, const char *path, const char *entry, unsigned char **data, size_t *len)
{
	fz_archive *zip = NULL;
	fz_buffer *buf = NULL;
	char *p = NULL;
	int missing = 0;
	*data = NULL;
	*len = 0;
	fz_var(zip);
	fz_var(buf);
	fz_var(p);
	fz_var(missing);
	fz_try(CTX)
	{
		p = os_path(CTX, path);
		zip = open_archive_at(CTX, p);
		if (!fz_has_archive_entry(CTX, zip, entry))
			missing = 1;
		else
		{
			buf = fz_read_archive_entry(CTX, zip, entry);
			*len = buf->len;
			*data = fz_malloc(CTX, buf->len ? buf->len : 1);
			memcpy(*data, buf->data, buf->len);
		}
	}
	fz_always(CTX)
	{
		fz_drop_buffer(CTX, buf);
		fz_drop_archive(CTX, zip);
		fz_free(CTX, p);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return missing;
}

/* ---------------------------------------------------------------- EPUBs made from PDFs, drawn again as PDF pages */

/* A number at *s (skipping spaces), moving past it. */
static float pinned_num(const char **s)
{
	char *end;
	float v;
	while (**s == ' ')
		(*s)++;
	v = fz_strtof(*s, &end);
	*s = end;
	return v;
}

/* One tab-separated field of a script line: copied into `buf` (at most n-1 bytes); *s moves past its tab. */
static void pinned_field(const char **s, const char *end, char *buf, size_t n)
{
	size_t k = 0;
	while (*s < end && **s != '\t')
	{
		if (k + 1 < n)
			buf[k++] = **s;
		(*s)++;
	}
	buf[k] = 0;
	if (*s < end)
		(*s)++;
}

/*
 * Writes a PDF at `out` from the pages of a pdf2htmlEX EPUB, as pdfhtml.rs describes them in `script`, one
 * instruction per line (fields split by tabs; positions in CSS pixels, y measured down from the page's top):
 *   P w h                      a new page
 *   F id entry std             font `id` is the EPUB's file `entry`, or (none given, or unreadable) the standard
 *                              font `std` (Times-Roman, Helvetica-Bold…)
 *   I entry x y w h            a picture
 *   G id rgba abcd xy fs ls ws cont text
 *                              text in font `id`: colour and alpha; the line's matrix (CSS orientation); its
 *                              origin (the baseline's start); type size; letter and word spacing; whether it
 *                              carries on after the previous run; then the characters, with \1<n>\1 moving on n.
 * Fonts and pictures are read from the EPUB itself.
 */
int fo_pinned_pdf(fo_ctx *c, const char *epub, const char *script, size_t len, const char *out)
{
	/* As many fonts as the script names (a table that grows): with a fixed 512, text in the fonts after the
	 * 512th of a large e-book wasn't drawn, and nothing said so. The limit only guards against a bad number. */
	enum { MAX_FONTS = 1 << 20 };
	fz_font **fonts = NULL;
	int nfonts = 0;
	fz_archive *zip = NULL;
	fz_document_writer *w = NULL;
	fz_device *dev = NULL;
	fz_text *text = NULL;
	fz_buffer *buf = NULL;
	fz_image *img = NULL;
	char *p = NULL;
	float pen = 0;
	int i;
	fz_var(zip);
	fz_var(w);
	fz_var(dev);
	fz_var(text);
	fz_var(buf);
	fz_var(img);
	fz_var(p);
	fz_var(pen);
	fz_var(fonts);
	fz_var(nfonts);
	fz_try(CTX)
	{
		const char *s = script, *eof = script + len;
		p = os_path(CTX, epub);
		zip = open_archive_at(CTX, p);
		fz_free(CTX, p);
		p = NULL;
		p = os_path(CTX, out);
		w = fd_path(p) >= 0 ? fz_new_pdf_writer_with_output(CTX, open_output_at(CTX, p, 0), "compress") : fz_new_pdf_writer(CTX, p, "compress");
		while (s < eof)
		{
			const char *end = memchr(s, '\n', eof - s);
			char op, field[1024];
			if (!end)
				end = eof;
			op = *s;
			s += (s + 1 < end && s[1] == '\t') ? 2 : 1;
			if (op == 'P')
			{
				float pw = pinned_num(&s), ph = pinned_num(&s);
				if (dev)
					fz_end_page(CTX, w);
				dev = fz_begin_page(CTX, w, fz_make_rect(0, 0, pw, ph));
			}
			else if (op == 'F')
			{
				int id;
				char std[64];
				pinned_field(&s, end, field, sizeof field);
				id = atoi(field);
				pinned_field(&s, end, field, sizeof field);
				pinned_field(&s, end, std, sizeof std);
				if (!std[0])
					fz_strlcpy(std, "Times-Roman", sizeof std);
				if (id >= nfonts && id < MAX_FONTS)
				{
					int want = id + 64;
					fonts = fz_realloc_array(CTX, fonts, want, fz_font *);
					memset(fonts + nfonts, 0, (size_t)(want - nfonts) * sizeof *fonts);
					nfonts = want;
				}
				if (id >= 0 && id < nfonts && !fonts[id])
				{
					if (field[0])
					{
						fz_try(CTX)
						{
							buf = fz_read_archive_entry(CTX, zip, field);
							fonts[id] = fz_new_font_from_buffer(CTX, NULL, buf, 0, 0);
						}
						fz_always(CTX)
						{
							fz_drop_buffer(CTX, buf);
							buf = NULL;
						}
						fz_catch(CTX)
							fz_report_error(CTX);
					}
					/* A font the book doesn't carry, or one FreeType can't read: the lines keep their places,
					 * and their text, in the nearest standard one. */
					if (!fonts[id])
						fonts[id] = fz_new_base14_font(CTX, std);
				}
			}
			else if (op == 'I' && dev)
			{
				float x, y, iw, ih;
				pinned_field(&s, end, field, sizeof field);
				x = pinned_num(&s), y = pinned_num(&s), iw = pinned_num(&s), ih = pinned_num(&s);
				fz_try(CTX)
				{
					buf = fz_read_archive_entry(CTX, zip, field);
					img = fz_new_image_from_buffer(CTX, buf);
					fz_fill_image(CTX, dev, img, fz_make_matrix(iw, 0, 0, ih, x, y), 1, fz_default_color_params);
				}
				fz_always(CTX)
				{
					fz_drop_image(CTX, img);
					img = NULL;
					fz_drop_buffer(CTX, buf);
					buf = NULL;
				}
				fz_catch(CTX)
					fz_report_error(CTX);
			}
			else if (op == 'G' && dev)
			{
				float rgb[3], alpha, m[4], ox, oy, fs, ls, ws;
				int id, cont;
				fz_font *font;
				id = (int)pinned_num(&s);
				rgb[0] = pinned_num(&s), rgb[1] = pinned_num(&s), rgb[2] = pinned_num(&s), alpha = pinned_num(&s);
				m[0] = pinned_num(&s), m[1] = pinned_num(&s), m[2] = pinned_num(&s), m[3] = pinned_num(&s);
				ox = pinned_num(&s), oy = pinned_num(&s);
				fs = pinned_num(&s), ls = pinned_num(&s), ws = pinned_num(&s);
				cont = (int)pinned_num(&s);
				if (s < end && *s == '\t')
					s++;
				font = id >= 0 && id < nfonts ? fonts[id] : NULL;
				if (!cont)
					pen = 0;
				if (font)
				{
				text = fz_new_text(CTX);
				while (s < end)
				{
					int ucs, gid;
					if (*s == 1)
					{
						s++;
						pen += pinned_num(&s);
						while (s < end && *s != 1)
							s++;
						if (s < end)
							s++;
						continue;
					}
					s += fz_chartorune(&ucs, s);
					gid = fz_encode_character(CTX, font, ucs);
					/* Glyph space is y-up; the line's matrix is in CSS's y-down orientation. */
					fz_show_glyph(CTX, text, font,
						fz_make_matrix(fs * m[0], fs * m[1], -fs * m[2], -fs * m[3], ox + m[0] * pen, oy + m[1] * pen),
						gid, ucs, 0, 0, FZ_BIDI_LTR, FZ_LANG_UNSET);
					pen += fz_advance_glyph(CTX, font, gid, 0) * fs + ls + (ucs == ' ' ? ws : 0);
				}
				fz_fill_text(CTX, dev, text, fz_identity, fz_device_rgb(CTX), rgb, alpha, fz_default_color_params);
				fz_drop_text(CTX, text);
				text = NULL;
				}
			}
			s = end + 1;
		}
		if (dev)
			fz_end_page(CTX, w);
		fz_close_document_writer(CTX, w);
	}
	fz_always(CTX)
	{
		fz_drop_text(CTX, text);
		fz_drop_buffer(CTX, buf);
		fz_drop_image(CTX, img);
		for (i = 0; i < nfonts; i++)
			fz_drop_font(CTX, fonts[i]);
		fz_free(CTX, fonts);
		fz_drop_document_writer(CTX, w);
		fz_drop_archive(CTX, zip);
		fz_free(CTX, p);
	}
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}

/* ---------------------------------------------------------------- PDF/A
 *
 * PDF/A (ISO 19005) parts 1, 2 and 3, level b: the file looks the same wherever and whenever it's opened. MuPDF has
 * no PDF/A support, so these are our own. fo_pdfa_check looks at what a reader reaches from the catalog (actions,
 * LZW data, pictures, transfer functions...), runs every page's and appearance's content through a processor that
 * notes the fonts and device colours really used, and looks at the pages, annotations and attachments.
 * fo_pdfa_fix makes a document (a copy opened for it) conform as far as it can; the caller saves it unencrypted
 * and checks the result again. */

#include <ft2build.h>
#include FT_FREETYPE_H

#define PA_GRAY 1
#define PA_RGB 2
#define PA_CMYK 4
#define PA_DIGIT(ch) ((ch) >= '0' && (ch) <= '9')

/* ---- XMP as PDF/A takes it (ISO 19005-1 6.7, -2 6.6): properties from the XMP schemas it lists, with values of
 * their types, or from extension schemas the packet (or the document's) describes. The lists are veraPDF's. */

/* A small XML parser for XMP packets. MuPDF's drops namespace prefixes from tag names, and XMP is all about them:
 * this keeps names as written. Elements, attributes, text (entities decoded), CDATA; comments, processing
 * instructions and DOCTYPEs are skipped. Throws on what isn't well formed. */
typedef struct pa_xnode
{
	char *name; /* NULL for text */
	char *text;
	char **atts; /* name, value, name, value... */
	int natts;
	struct pa_xnode *up, *down, *last, *next;
} pa_xnode;

typedef struct
{
	fz_pool *pool;
	pa_xnode doc;
} pa_xdoc;

static int pa_xspace(int c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static char *pa_xdup(fz_context *ctx, pa_xdoc *d, const char *s, size_t n)
{
	char *out = fz_pool_alloc(ctx, d->pool, n + 1);
	memcpy(out, s, n);
	out[n] = 0;
	return out;
}

/* Text with its entities decoded. */
static char *pa_xdecode(fz_context *ctx, pa_xdoc *d, const char *s, size_t n)
{
	char *out = fz_pool_alloc(ctx, d->pool, n * 2 + 1), *o = out;
	const char *e = s + n;
	while (s < e)
	{
		if (*s != '&')
		{
			*o++ = *s++;
			continue;
		}
		if (!strncmp(s, "&lt;", 4))
			*o++ = '<', s += 4;
		else if (!strncmp(s, "&gt;", 4))
			*o++ = '>', s += 4;
		else if (!strncmp(s, "&amp;", 5))
			*o++ = '&', s += 5;
		else if (!strncmp(s, "&quot;", 6))
			*o++ = '"', s += 6;
		else if (!strncmp(s, "&apos;", 6))
			*o++ = '\'', s += 6;
		else if (s[1] == '#')
		{
			char *end;
			long c = s[2] == 'x' ? strtol(s + 3, &end, 16) : strtol(s + 2, &end, 10);
			if (*end != ';' || c <= 0 || c > 0x10ffff)
				fz_throw(ctx, FZ_ERROR_SYNTAX, "bad character reference");
			o += fz_runetochar(o, (int)c);
			s = end + 1;
		}
		else
			fz_throw(ctx, FZ_ERROR_SYNTAX, "unknown entity");
	}
	*o = 0;
	return out;
}

static pa_xnode *pa_xadd(fz_context *ctx, pa_xdoc *d, pa_xnode *parent)
{
	pa_xnode *n = fz_pool_alloc(ctx, d->pool, sizeof *n);
	memset(n, 0, sizeof *n);
	n->up = parent;
	if (parent->last)
		parent->last->next = n;
	else
		parent->down = n;
	parent->last = n;
	return n;
}

static void pa_xparse(fz_context *ctx, pa_xdoc *d, const char *s)
{
	pa_xnode *cur = &d->doc;
	while (*s)
	{
		const char *start = s;
		if (*s != '<')
		{
			int blank = 1;
			while (*s && *s != '<')
				blank &= pa_xspace(*s++);
			if (!blank)
			{
				pa_xnode *t = pa_xadd(ctx, d, cur);
				t->text = pa_xdecode(ctx, d, start, s - start);
			}
			continue;
		}
		if (!strncmp(s, "<?", 2) || !strncmp(s, "<!--", 4))
		{
			const char *end = strstr(s, s[1] == '?' ? "?>" : "-->");
			if (!end)
				fz_throw(ctx, FZ_ERROR_SYNTAX, "unterminated");
			s = end + (s[1] == '?' ? 2 : 3);
		}
		else if (!strncmp(s, "<![CDATA[", 9))
		{
			const char *end = strstr(s, "]]>");
			pa_xnode *t;
			if (!end)
				fz_throw(ctx, FZ_ERROR_SYNTAX, "unterminated");
			t = pa_xadd(ctx, d, cur);
			t->text = pa_xdup(ctx, d, s + 9, end - s - 9);
			s = end + 3;
		}
		else if (s[1] == '!')
		{
			const char *end = strchr(s, '>');
			if (!end)
				fz_throw(ctx, FZ_ERROR_SYNTAX, "unterminated");
			s = end + 1;
		}
		else if (s[1] == '/')
		{
			const char *name = s + 2, *end = name;
			while (*end && *end != '>' && !pa_xspace(*end))
				end++;
			if (cur == &d->doc || strlen(cur->name) != (size_t)(end - name) || strncmp(cur->name, name, end - name))
				fz_throw(ctx, FZ_ERROR_SYNTAX, "mismatched end tag");
			while (pa_xspace(*end))
				end++;
			if (*end != '>')
				fz_throw(ctx, FZ_ERROR_SYNTAX, "bad end tag");
			s = end + 1;
			cur = cur->up;
		}
		else
		{
			pa_xnode *el = pa_xadd(ctx, d, cur);
			const char *name = s + 1, *end = name;
			char *atts[64];
			int n = 0;
			while (*end && *end != '>' && *end != '/' && !pa_xspace(*end))
				end++;
			if (end == name)
				fz_throw(ctx, FZ_ERROR_SYNTAX, "bad tag");
			el->name = pa_xdup(ctx, d, name, end - name);
			s = end;
			for (;;)
			{
				const char *an, *ae, *v;
				char q;
				while (pa_xspace(*s))
					s++;
				if (*s == '>' || (s[0] == '/' && s[1] == '>'))
					break;
				an = s;
				while (*s && *s != '=' && !pa_xspace(*s) && *s != '>' && *s != '/')
					s++;
				ae = s;
				while (pa_xspace(*s))
					s++;
				if (*s != '=' || ae == an)
					fz_throw(ctx, FZ_ERROR_SYNTAX, "bad attribute");
				s++;
				while (pa_xspace(*s))
					s++;
				q = *s;
				if (q != '"' && q != '\'')
					fz_throw(ctx, FZ_ERROR_SYNTAX, "unquoted attribute");
				v = ++s;
				while (*s && *s != q)
					s++;
				if (!*s || n + 2 > (int)nelem(atts))
					fz_throw(ctx, FZ_ERROR_SYNTAX, "bad attribute");
				atts[n++] = pa_xdup(ctx, d, an, ae - an);
				atts[n++] = pa_xdecode(ctx, d, v, s - v);
				s++;
			}
			el->natts = n / 2;
			el->atts = fz_pool_alloc(ctx, d->pool, (n ? n : 1) * sizeof(char *));
			memcpy(el->atts, atts, n * sizeof(char *));
			if (*s == '/')
				s += 2;
			else
			{
				s++;
				cur = el;
			}
		}
	}
	if (cur != &d->doc)
		fz_throw(ctx, FZ_ERROR_SYNTAX, "unclosed element");
}

static pa_xdoc *pa_parse_xmp(fz_context *ctx, const char *xmp)
{
	fz_pool *pool = fz_new_pool(ctx);
	pa_xdoc *d = NULL;
	fz_try(ctx)
	{
		d = fz_pool_alloc(ctx, pool, sizeof *d);
		memset(d, 0, sizeof *d);
		d->pool = pool;
		pa_xparse(ctx, d, xmp);
	}
	fz_catch(ctx)
	{
		fz_drop_pool(ctx, pool);
		fz_rethrow_if(ctx, FZ_ERROR_TRYLATER);
		fz_ignore_error(ctx);
		d = NULL;
	}
	return d;
}

static void pa_xdrop(fz_context *ctx, pa_xdoc *d)
{
	if (d)
		fz_drop_pool(ctx, d->pool);
}

static pa_xnode *pa_xroot(pa_xdoc *d)
{
	pa_xnode *n = d ? d->doc.down : NULL;
	while (n && !n->name)
		n = n->next;
	return n;
}

static const char *pa_xatt(pa_xnode *n, const char *name)
{
	for (int i = 0; n && i < n->natts; i++)
		if (!strcmp(n->atts[2 * i], name))
			return n->atts[2 * i + 1];
	return NULL;
}

/* The i'th attribute's value (and its name in *name), or NULL. */
static const char *pa_xatt_i(pa_xnode *n, int i, const char **name)
{
	if (!n || i >= n->natts)
		return NULL;
	*name = n->atts[2 * i];
	return n->atts[2 * i + 1];
}

static pa_xnode *pa_xup(pa_xnode *n)
{
	return n && n->up && n->up->name ? n->up : NULL;
}

static char *pa_xtag(pa_xnode *n) { return n ? n->name : NULL; }
static pa_xnode *pa_xdown(pa_xnode *n) { return n ? n->down : NULL; }
static pa_xnode *pa_xnext(pa_xnode *n) { return n ? n->next : NULL; }
static char *pa_xtext(pa_xnode *n) { return n && !n->name ? n->text : NULL; }

#define PA_RDF_NS "http://www.w3.org/1999/02/22-rdf-syntax-ns#"
#define PA_EXT_NS "http://www.aiim.org/pdfa/ns/extension/"
#define PA_SCHEMA_NS "http://www.aiim.org/pdfa/ns/schema#"
#define PA_PROP_NS "http://www.aiim.org/pdfa/ns/property#"
#define PA_TYPE_NS "http://www.aiim.org/pdfa/ns/type#"
#define PA_FIELD_NS "http://www.aiim.org/pdfa/ns/field#"
#define PA_PDFAID_NS "http://www.aiim.org/pdfa/ns/id/"

/* A schema's properties, "Name=type|...": a type left out is any; "+" before a name: from PDF/A-2 on. `part`: the
 * first part that lists the schema. */
static const struct
{
	const char *uri;
	int part;
	const char *props;
} pa_xmp_schemas[] = {
	{ "http://purl.org/dc/elements/1.1/", 1, "contributor=bag text|coverage=text|creator=seq text|date=seq date|description=lang alt|format=text|"
		"identifier=text|language=bag text|publisher=bag text|relation=bag text|rights=lang alt|source=text|subject=bag text|title=lang alt|type=bag text" },
	{ "http://ns.adobe.com/xap/1.0/", 1, "Advisory=bag text|BaseURL=text|CreateDate=date|CreatorTool=text|Identifier=bag text|MetadataDate=date|"
		"ModifyDate=date|Nickname=text|Thumbnails=alt struct|+Label=text|+Rating=real" },
	{ "http://ns.adobe.com/xap/1.0/rights/", 1, "Certificate=text|Marked=boolean|Owner=bag text|UsageTerms=lang alt|WebStatement=text" },
	{ "http://ns.adobe.com/xap/1.0/mm/", 1, "DerivedFrom=struct|DocumentID=text|History=seq struct|InstanceID=text|ManagedFrom=struct|Manager=text|"
		"ManageTo=text|ManageUI=text|ManagerVariant=text|RenditionClass=text|RenditionParams=text|VersionID=text|Versions=seq struct|LastURL=text|"
		"RenditionOf=struct|SaveID=integer" },
	{ "http://ns.adobe.com/xap/1.0/bj/", 1, "JobRef=bag struct" },
	{ "http://ns.adobe.com/xap/1.0/t/pg/", 1, "MaxPageSize=struct|NPages=integer|+Fonts=bag struct|+Colorants=seq struct|+PlateNames=seq text" },
	{ "http://ns.adobe.com/pdf/1.3/", 1, "Keywords=text|PDFVersion=text|Producer=text" },
	{ "http://ns.adobe.com/photoshop/1.0/", 1, "AuthorsPosition=text|CaptionWriter=text|Category=text|City=text|Country=text|Credit=text|DateCreated=date|"
		"Headline=text|Instructions=text|Source=text|State=text|SupplementalCategories|TransmissionReference=text|Urgency=integer" },
	{ "http://ns.adobe.com/tiff/1.0/", 1, "ImageWidth=integer|ImageLength=integer|BitsPerSample=seq integer|Compression=integer|PhotometricInterpretation=integer|"
		"Orientation=integer|SamplesPerPixel=integer|PlanarConfiguration=integer|YCbCrSubSampling=seq integer|YCbCrPositioning=integer|"
		"XResolution=text|YResolution=text|ResolutionUnit=integer|TransferFunction=seq integer|WhitePoint=seq text|PrimaryChromaticities=seq text|"
		"YCbCrCoefficients=seq text|ReferenceBlackWhite=seq text|DateTime=date|ImageDescription=lang alt|Make=text|Model=text|Software=text|"
		"Artist=text|Copyright=lang alt" },
	{ "http://ns.adobe.com/exif/1.0/", 1, "ExifVersion=text|FlashpixVersion=text|ColorSpace=integer|ComponentsConfiguration=seq integer|"
		"CompressedBitsPerPixel=text|PixelXDimension=integer|PixelYDimension=integer|MakerNote=text|UserComment=lang alt|RelatedSoundFile=text|"
		"DateTimeOriginal=date|DateTimeDigitized=date|ExposureTime=text|FNumber=text|ExposureProgram=integer|SpectralSensitivity=text|"
		"ISOSpeedRatings=seq integer|OECF=struct|ShutterSpeedValue=text|ApertureValue=text|BrightnessValue=text|ExposureBiasValue=text|"
		"MaxApertureValue=text|SubjectDistance=text|MeteringMode=integer|LightSource=integer|Flash=struct|FocalLength=text|SubjectArea=seq integer|"
		"FlashEnergy=text|SpatialFrequencyResponse=struct|FocalPlaneXResolution=text|FocalPlaneYResolution=text|FocalPlaneResolutionUnit=integer|"
		"SubjectLocation=seq integer|ExposureIndex=text|SensingMethod=integer|FileSource=integer|SceneType=integer|CFAPattern=struct|"
		"CustomRendered=integer|ExposureMode=integer|WhiteBalance=integer|DigitalZoomRatio=text|FocalLengthIn35mmFilm=integer|"
		"SceneCaptureType=integer|GainControl=integer|Contrast=integer|Saturation=integer|Sharpness=integer|DeviceSettingDescription=struct|"
		"SubjectDistanceRange=integer|ImageUniqueID=text|GPSVersionID=text|GPSLatitude=text|GPSLongitude=text|GPSAltitudeRef=integer|"
		"GPSAltitude=text|GPSTimeStamp=date|GPSSatellites=text|GPSStatus=text|GPSMeasureMode=text|GPSDOP=text|GPSSpeedRef=text|GPSSpeed=text|"
		"GPSTrackRef=text|GPSTrack=text|GPSImgDirectionRef=text|GPSImgDirection=text|GPSMapDatum=text|GPSDestLatitude=text|GPSDestLongitude=text|"
		"GPSDestBearingRef=text|GPSDestBearing=text|GPSDestDistanceRef=text|GPSDestDistance=text|GPSProcessingMethod=text|GPSAreaInformation=text|"
		"GPSDifferential=integer" },
	{ "http://ns.adobe.com/exif/1.0/aux/", 2, "Lens=text|SerialNumber=text" },
	{ "http://ns.adobe.com/camera-raw-settings/1.0/", 2, "AutoBrightness=boolean|AutoContrast=boolean|AutoExposure=boolean|AutoShadows=boolean|"
		"BlueHue=integer|BlueSaturation=integer|Brightness=integer|CameraProfile=text|ChromaticAberrationB=integer|ChromaticAberrationR=integer|"
		"ColorNoiseReduction=integer|Contrast=integer|CropTop=real|CropLeft=real|CropBottom=real|CropRight=real|CropAngle=real|CropWidth=real|"
		"CropHeight=real|CropUnits=integer|Exposure=real|GreenHue=integer|GreenSaturation=integer|HasCrop=boolean|HasSettings=boolean|"
		"LuminanceSmoothing=integer|RawFileName=text|RedHue=integer|RedSaturation=integer|Saturation=integer|Shadows=integer|ShadowTint=integer|"
		"Sharpness=integer|Temperature=integer|Tint=integer|ToneCurve=seq text|ToneCurveName=text|Version=text|VignetteAmount=integer|"
		"VignetteMidpoint=integer|WhiteBalance=text" },
	{ "http://ns.adobe.com/xmp/1.0/DynamicMedia/", 2, "projectRef=struct|videoFrameRate=text|videoFrameSize=struct|videoPixelAspectRatio=text|"
		"videoPixelDepth=text|videoColorSpace=text|videoAlphaMode=text|videoAlphaPremultipleColor=struct|videoAlphaUnityIsTransparent=boolean|"
		"videoCompressor=text|videoFieldOrder=text|pullDown=text|audioSampleRate=integer|audioSampleType=text|audioChannelType=text|"
		"audioCompressor=text|speakerPlacement=text|fileDataRate=text|startTimecode=struct|altTimecode=struct|duration=struct|scene=text|"
		"shotName=text|shotDate=date|shotLocation=text|logComment=text|markers=seq struct|contributedMedia=bag struct|absPeakAudioFilePath=text|"
		"relativePeakAudioFilePath=text|videoModDate=date|audioModDate=date|metadataModDate=date|artist=text|album=text|trackNumber=integer|"
		"genre=text|copyright=text|releaseDate=date|composer=text|engineer=text|tempo=real|instrument=text|introTime=struct|outCue=struct|"
		"relativeTimestamp=struct|loop=boolean|numberOfBeats=real|key=text|stretchMode=text|timeScaleParams=struct|resampleParams=struct|"
		"beatSpliceParams=struct|timeSignature=text|scaleType=text|tapeName=text|altTapeName=text" },
};

/* Value types XMP defines (extension schemas may use them), lower case as compared. */
static const char *pa_xmp_simple[] = { "text", "integer", "real", "boolean", "date", "uri", "url", "xpath", "locale", "mimetype", "propername",
	"agentname", "rational", "renditionclass", "gpscoordinate", "lang alt", "any", NULL };
static const char *pa_xmp_structs[] = { "struct", "dimensions", "thumbnail", "font", "colorant", "resourceevent", "resourceref", "version", "job",
	"flash", "oecf/sfr", "cfapattern", "devicesettings", "marker", "media", "projectlink", "resamplestretch", "time", "timecode",
	"timescalestretch", "beatsplicestretch", NULL };

typedef struct
{
	const char *ns, *name, *type;
} pa_xprop;

typedef struct
{
	fz_context *ctx;
	int part;
	char *why;
	size_t size;
	pa_xprop *props; /* described by extension schemas */
	int nprops, cap;
	const char **types; /* value types extension schemas define */
	int ntypes, tcap;
	int strict;         /* a property of no known type counts against the packet */
} pa_xmpck;

/* Notes the first problem found; 0, so callers can return it. */
static int pa_xbad(pa_xmpck *x, const char *fmt, const char *a, const char *b)
{
	if (!x->why[0])
		fz_snprintf(x->why, x->size, fmt, a ? a : "", b ? b : "");
	return 0;
}

static const char *pa_local(const char *qname)
{
	const char *c = strchr(qname, ':');
	return c ? c + 1 : qname;
}

static int pa_prefix_is(const char *qname, const char *prefix)
{
	size_t n = strlen(prefix);
	return !strncmp(qname, prefix, n) && qname[n] == ':';
}

/* The namespace a qualified name is in, as declared on `el` or above it (NULL: none). */
static const char *pa_ns(pa_xnode *el, const char *qname)
{
	const char *c = strchr(qname, ':');
	char att[80];
	if (!c)
		return NULL;
	if (c - qname == 3 && !strncmp(qname, "xml", 3))
		return "http://www.w3.org/XML/1998/namespace";
	if ((size_t)(c - qname) + 7 > sizeof att)
		return NULL;
	fz_snprintf(att, sizeof att, "xmlns:%.*s", (int)(c - qname), qname);
	for (; el; el = pa_xup(el))
	{
		const char *v = pa_xatt(el, att);
		if (v)
			return v;
	}
	return NULL;
}

static int pa_is(pa_xnode *el, const char *ns, const char *local)
{
	const char *tag = pa_xtag(el), *uri;
	return tag && !strcmp(pa_local(tag), local) && (uri = pa_ns(el, tag)) && !strcmp(uri, ns);
}

static pa_xnode *pa_first_el(pa_xnode *el)
{
	for (pa_xnode *k = pa_xdown(el); k; k = pa_xnext(k))
		if (pa_xtag(k))
			return k;
	return NULL;
}

/* An element's simple value: its text (or rdf:resource); NULL when it holds elements or is a structure. */
static const char *pa_simple(pa_xnode *el)
{
	const char *text = "", *pt = pa_xatt(el, "rdf:parseType");
	pa_xnode *first = pa_first_el(el), *holder = pt && !strcmp(pt, "Resource") ? el : first && pa_is(first, PA_RDF_NS, "Description") ? first : NULL;
	/* A qualified value: rdf:value, with qualifiers beside it. */
	if (holder)
	{
		if (pa_xatt(holder, "rdf:value"))
			return pa_xatt(holder, "rdf:value");
		for (pa_xnode *k = pa_xdown(holder); k; k = pa_xnext(k))
			if (pa_xtag(k) && pa_is(k, PA_RDF_NS, "value"))
				return pa_simple(k);
		return NULL;
	}
	if (pt)
		return NULL;
	for (pa_xnode *k = pa_xdown(el); k; k = pa_xnext(k))
	{
		if (pa_xtag(k))
			return NULL;
		text = pa_xtext(k);
	}
	if (!*text && pa_xatt(el, "rdf:resource"))
		text = pa_xatt(el, "rdf:resource");
	return text;
}

/* An ISO 8601 date as XMP writes them: YYYY[-MM[-DD[Thh:mm[:ss[.s]][Z|+hh:mm]]]]. */
static int pa_xmp_date(const char *s)
{
	int n;
	while (*s == ' ' || *s == '\n' || *s == '\r' || *s == '\t')
		s++;
	if (*s == '-')
		s++;
	for (n = 0; PA_DIGIT(*s); n++)
		s++;
	if (n < 1 || n > 4)
		return 0;
	for (int part = 0; part < 2 && *s == '-'; part++)
	{
		if (!PA_DIGIT(s[1]) || !PA_DIGIT(s[2]))
			return 0;
		s += 3;
	}
	if (*s == 'T')
	{
		if (!PA_DIGIT(s[1]) || !PA_DIGIT(s[2]) || s[3] != ':' || !PA_DIGIT(s[4]) || !PA_DIGIT(s[5]))
			return 0;
		s += 6;
		if (*s == ':')
		{
			if (!PA_DIGIT(s[1]) || !PA_DIGIT(s[2]))
				return 0;
			s += 3;
			if (*s == '.')
			{
				if (!PA_DIGIT(s[1]))
					return 0;
				for (s++; PA_DIGIT(*s); s++)
					;
			}
		}
		if (*s == 'Z')
			s++;
		else if (*s == '+' || *s == '-')
		{
			if (!PA_DIGIT(s[1]) || !PA_DIGIT(s[2]) || s[3] != ':' || !PA_DIGIT(s[4]) || !PA_DIGIT(s[5]))
				return 0;
			s += 6;
		}
	}
	while (*s == ' ' || *s == '\n' || *s == '\r' || *s == '\t')
		s++;
	return *s == 0;
}

static int pa_number(const char *s, int real)
{
	int digits = 0, dot = 0;
	if (*s == '+' || *s == '-')
		s++;
	for (; *s; s++)
	{
		if (PA_DIGIT(*s))
			digits++;
		else if (*s == '.' && real && !dot)
			dot = 1;
		else
			return 0;
	}
	return digits > 0;
}

/* `type` lower case with single spaces, "Closed Choice of" and the like taken off. */
static void pa_norm_type(const char *type, char *out, size_t size)
{
	size_t n = 0;
	int space = 0;
	for (; *type && n + 1 < size; type++)
	{
		if (*type == ' ' || *type == '\t' || *type == '\n' || *type == '\r')
			space = n > 0;
		else
		{
			if (space && n + 2 < size)
				out[n++] = ' ';
			space = 0;
			out[n++] = (char)fz_tolower((unsigned char)*type);
		}
	}
	out[n] = 0;
	for (;;)
	{
		const char *pre = "closed choice of ";
		if (strncmp(out, pre, strlen(pre)))
			pre = "open choice of ";
		if (strncmp(out, pre, strlen(pre)))
			break;
		memmove(out, out + strlen(pre), strlen(out + strlen(pre)) + 1);
	}
}

static int pa_in(const char *s, const char **list)
{
	for (int i = 0; list[i]; i++)
		if (!strcmp(s, list[i]))
			return 1;
	return 0;
}

static int pa_type_known(pa_xmpck *x, const char *type)
{
	char t[64];
	const char *base = t;
	pa_norm_type(type, t, sizeof t);
	if (!strncmp(t, "bag ", 4) || !strncmp(t, "seq ", 4) || (!strncmp(t, "alt ", 4) && strcmp(t, "alt")))
		base = t + 4;
	if (pa_in(base, pa_xmp_simple) || pa_in(base, pa_xmp_structs))
		return 1;
	for (int i = 0; i < x->ntypes; i++)
	{
		char d[64];
		pa_norm_type(x->types[i], d, sizeof d);
		if (!strcmp(base, d))
			return 1;
	}
	return 0;
}

/* Whether a value (an element, or an attribute's `text`) is of `type`. */
static int pa_value_ok(pa_xmpck *x, pa_xnode *el, const char *text, const char *type, int depth)
{
	char t[64];
	pa_norm_type(type, t, sizeof t);
	if (depth > 8 || !strcmp(t, "any"))
		return 1;
	if (!strcmp(t, "lang alt"))
	{
		pa_xnode *alt = el ? pa_first_el(el) : NULL;
		if (!alt || !pa_is(alt, PA_RDF_NS, "Alt"))
			return 0;
		for (pa_xnode *li = pa_xdown(alt); li; li = pa_xnext(li))
			if (pa_xtag(li) && (!pa_is(li, PA_RDF_NS, "li") || !pa_xatt(li, "xml:lang") || !pa_simple(li)))
				return 0;
		return 1;
	}
	if (!strncmp(t, "bag ", 4) || !strncmp(t, "seq ", 4) || !strncmp(t, "alt ", 4))
	{
		const char *kind = t[0] == 'b' ? "Bag" : t[0] == 's' ? "Seq" : "Alt";
		pa_xnode *arr = el ? pa_first_el(el) : NULL;
		if (!arr || !pa_is(arr, PA_RDF_NS, kind))
			return 0;
		for (pa_xnode *li = pa_xdown(arr); li; li = pa_xnext(li))
			if (pa_xtag(li) && (!pa_is(li, PA_RDF_NS, "li") || !pa_value_ok(x, li, NULL, t + 4, depth + 1)))
				return 0;
		return 1;
	}
	if (pa_in(t, pa_xmp_structs) || !pa_in(t, pa_xmp_simple))
	{
		/* A structure (its fields aren't checked): written out, not as plain text. */
		const char *s;
		if (!el)
			return 0;
		s = pa_simple(el);
		if (!s)
			return 1;
		for (int i = 0;; i++)
		{
			const char *name, *v = pa_xatt_i(el, i, &name);
			if (!v)
				break;
			if (strncmp(name, "xmlns", 5) && strncmp(name, "rdf:", 4) && strncmp(name, "xml:", 4))
				return 1;
		}
		while (*s == ' ' || *s == '\n' || *s == '\r' || *s == '\t')
			s++;
		return *s == 0 && !pa_xatt(el, "rdf:resource");
	}
	if (el && !(text = pa_simple(el)))
		return 0;
	if (!strcmp(t, "boolean"))
		return !strcmp(text, "True") || !strcmp(text, "False");
	if (!strcmp(t, "integer"))
		return pa_number(text, 0);
	if (!strcmp(t, "real"))
		return pa_number(text, 1);
	if (!strcmp(t, "date"))
		return pa_xmp_date(text);
	return 1;
}

/* A structure's fields (an rdf:li or property holding one): elements, and attributes as simple values. */
typedef struct
{
	const char *qname, *text;
	pa_xnode *el;
} pa_xfield;

static int pa_fields(pa_xmpck *x, pa_xnode *holder, pa_xfield *out, int max)
{
	pa_xnode *body = holder;
	int n = 0;
	if (!pa_xatt(holder, "rdf:parseType"))
	{
		body = pa_first_el(holder);
		if (!body || !pa_is(body, PA_RDF_NS, "Description"))
			return -1;
	}
	for (int i = 0;; i++)
	{
		const char *name, *v = pa_xatt_i(body, i, &name);
		if (!v)
			break;
		if (!strncmp(name, "xmlns", 5) || !strncmp(name, "rdf:", 4) || !strncmp(name, "xml:", 4))
			continue;
		if (n == max)
			return -1;
		out[n].qname = name, out[n].text = v, out[n].el = NULL;
		n++;
	}
	for (pa_xnode *k = pa_xdown(body); k; k = pa_xnext(k))
	{
		if (!pa_xtag(k))
			continue;
		if (n == max)
			return -1;
		out[n].qname = pa_xtag(k), out[n].text = NULL, out[n].el = k;
		n++;
	}
	return n;
}

/* The fields of one extension structure (pdfaSchema, pdfaProperty...): each must be one of `names` in namespace
 * `ns` with prefix `prefix`, those in `required` present, and all text but `seqs`. Fills `vals` (NULL when absent). */
static int pa_ext_struct(pa_xmpck *x, pa_xnode *holder, const char *ns, const char *prefix, const char **names, const char *required,
	const char *seqs, const char **vals, pa_xnode **els)
{
	pa_xfield fields[16];
	int n = pa_fields(x, holder, fields, nelem(fields));
	if (n < 0)
		return pa_xbad(x, "an extension schema written in a way PDF/A doesn't take (%s)", prefix, NULL);
	for (int i = 0; names[i]; i++)
		vals[i] = NULL, els[i] = NULL;
	for (int f = 0; f < n; f++)
	{
		const char *local = pa_local(fields[f].qname), *uri = pa_ns(fields[f].el ? fields[f].el : holder, fields[f].qname);
		int i;
		for (i = 0; names[i]; i++)
			if (!strcmp(local, names[i]))
				break;
		if (!names[i] || !uri || strcmp(uri, ns))
			return pa_xbad(x, "an extension schema with a field PDF/A doesn't define (%s)", fields[f].qname, NULL);
		if (!pa_prefix_is(fields[f].qname, prefix))
			return pa_xbad(x, "an extension schema field without its required prefix (%s, not %s)", fields[f].qname, prefix);
		if (strstr(seqs, names[i]))
		{
			pa_xnode *seq = fields[f].el ? pa_first_el(fields[f].el) : NULL;
			if (!seq || !pa_is(seq, PA_RDF_NS, "Seq"))
				return pa_xbad(x, "an extension schema's %s that isn't a list (Seq)", fields[f].qname, NULL);
			els[i] = seq;
			vals[i] = "";
		}
		else
		{
			const char *v = fields[f].el ? pa_simple(fields[f].el) : fields[f].text;
			if (!v)
				return pa_xbad(x, "an extension schema's %s that isn't text", fields[f].qname, NULL);
			vals[i] = v;
		}
	}
	for (int i = 0; names[i]; i++)
		if (!vals[i] && strchr(required, '0' + i))
			return pa_xbad(x, "an extension schema without its %s:%s", prefix, names[i]);
	return 1;
}

static void pa_xadd_prop(pa_xmpck *x, const char *ns, const char *name, const char *type)
{
	if (x->nprops == x->cap)
	{
		x->cap = x->cap ? x->cap * 2 : 16;
		x->props = fz_realloc_array(x->ctx, x->props, x->cap, pa_xprop);
	}
	x->props[x->nprops].ns = ns, x->props[x->nprops].name = name, x->props[x->nprops].type = type;
	x->nprops++;
}

static void pa_xadd_type(pa_xmpck *x, const char *name)
{
	if (x->ntypes == x->tcap)
	{
		x->tcap = x->tcap ? x->tcap * 2 : 8;
		x->types = fz_realloc_array(x->ctx, x->types, x->tcap, const char *);
	}
	x->types[x->ntypes++] = name;
}

/* pdfaExtension:schemas: checked, and what it describes noted. */
static int pa_ext_schemas(pa_xmpck *x, pa_xnode *el)
{
	static const char *schema_f[] = { "schema", "namespaceURI", "prefix", "property", "valueType", NULL };
	static const char *prop_f[] = { "name", "valueType", "category", "description", NULL };
	static const char *type_f[] = { "type", "namespaceURI", "prefix", "description", "field", NULL };
	static const char *field_f[] = { "name", "valueType", "description", NULL };
	const char *sv[5], *pv[4], *tv[5], *fv[3];
	pa_xnode *se[5], *pe[4], *te[5], *fe[3], *bag;
	int first = x->nprops;
	if (!pa_prefix_is(pa_xtag(el), "pdfaExtension"))
		return pa_xbad(x, "extension schemas without their required prefix (pdfaExtension)", NULL, NULL);
	bag = pa_first_el(el);
	if (!bag || !pa_is(bag, PA_RDF_NS, "Bag"))
		return pa_xbad(x, "extension schemas that aren't a list (Bag)", NULL, NULL);
	for (pa_xnode *li = pa_xdown(bag); li; li = pa_xnext(li))
	{
		if (!pa_xtag(li))
			continue;
		if (!pa_is(li, PA_RDF_NS, "li") || !pa_ext_struct(x, li, PA_SCHEMA_NS, "pdfaSchema", schema_f, "012", "property valueType", sv, se))
			return pa_xbad(x, "an extension schema written in a way PDF/A doesn't take", NULL, NULL);
		for (pa_xnode *p = se[3] ? pa_xdown(se[3]) : NULL; p; p = pa_xnext(p))
		{
			if (!pa_xtag(p))
				continue;
			if (!pa_is(p, PA_RDF_NS, "li") || !pa_ext_struct(x, p, PA_PROP_NS, "pdfaProperty", prop_f, "0123", "", pv, pe))
				return 0;
			if (strcmp(pv[2], "internal") && strcmp(pv[2], "external"))
				return pa_xbad(x, "an extension schema property whose category isn't internal or external (%s)", pv[0], NULL);
			pa_xadd_prop(x, sv[1], pv[0], pv[1]);
		}
		for (pa_xnode *t = se[4] ? pa_xdown(se[4]) : NULL; t; t = pa_xnext(t))
		{
			if (!pa_xtag(t))
				continue;
			if (!pa_is(t, PA_RDF_NS, "li") || !pa_ext_struct(x, t, PA_TYPE_NS, "pdfaType", type_f, "0123", "field", tv, te))
				return 0;
			pa_xadd_type(x, tv[0]);
			for (pa_xnode *f = te[4] ? pa_xdown(te[4]) : NULL; f; f = pa_xnext(f))
			{
				if (!pa_xtag(f))
					continue;
				if (!pa_is(f, PA_RDF_NS, "li") || !pa_ext_struct(x, f, PA_FIELD_NS, "pdfaField", field_f, "012", "", fv, fe))
					return 0;
				pa_xadd_prop(x, "", fv[0], fv[1]); /* a field: only its type is checked */
			}
		}
	}
	/* Every type named must be defined (types may come from any schema in the container). */
	for (int i = first; i < x->nprops; i++)
		if (!pa_type_known(x, x->props[i].type))
			return pa_xbad(x, "an extension schema property of a type nothing defines (%s: %s)", x->props[i].name, x->props[i].type);
	return 1;
}

/* One property (an element, or an attribute `qname`=`text` on `scope`). */
static int pa_xprop_ok(pa_xmpck *x, pa_xnode *scope, const char *qname, pa_xnode *el, const char *text)
{
	const char *uri = pa_ns(el ? el : scope, qname), *local = pa_local(qname);
	if (!uri)
		return pa_xbad(x, "a property in no namespace (%s)", qname, NULL);
	if (!strcmp(uri, PA_EXT_NS))
		return !strcmp(local, "schemas") ? 1 : pa_xbad(x, "%s isn't part of the extension schema container", qname, NULL);
	if (!strcmp(uri, PA_PDFAID_NS))
	{
		const char *v = el ? pa_simple(el) : text;
		if (!pa_prefix_is(qname, "pdfaid"))
			return pa_xbad(x, "PDF/A identification without its required prefix (%s, not pdfaid:)", qname, NULL);
		if (!v)
			return pa_xbad(x, "%s that isn't text", qname, NULL);
		if (!strcmp(local, "part"))
			return pa_number(v, 0) ? 1 : pa_xbad(x, "pdfaid:part that isn't a number (%s)", v, NULL);
		if (!strcmp(local, "conformance"))
			return !strcmp(v, "A") || !strcmp(v, "B") || (x->part >= 2 && !strcmp(v, "U")) ? 1 : pa_xbad(x, "pdfaid:conformance that isn't a level PDF/A has (%s)", v, NULL);
		if (!strcmp(local, "amd") || (!strcmp(local, "corr") && x->part >= 2))
			return 1;
		return pa_xbad(x, "%s isn't a PDF/A identification property", qname, NULL);
	}
	for (size_t s = 0; s < nelem(pa_xmp_schemas); s++)
	{
		const char *p;
		size_t n = strlen(local);
		if (strcmp(uri, pa_xmp_schemas[s].uri) || pa_xmp_schemas[s].part > x->part)
			continue;
		for (p = pa_xmp_schemas[s].props; p && *p; p = strchr(p, '|') ? strchr(p, '|') + 1 : NULL)
		{
			const char *name = p, *eq, *end = strchr(p, '|');
			char type[32] = "any";
			if (*name == '+')
			{
				if (x->part < 2)
					continue;
				name++;
			}
			if (!end)
				end = p + strlen(p);
			eq = memchr(name, '=', end - name);
			if ((size_t)((eq ? eq : end) - name) != n || strncmp(name, local, n))
				continue;
			if (eq)
				fz_strlcpy(type, eq + 1, fz_mini((int)(end - eq), (int)sizeof type));
			else if (x->strict)
				return pa_xbad(x, "%s, of a kind Paginaut doesn't check", qname, NULL);
			return pa_value_ok(x, el, text, type, 0) ? 1 : pa_xbad(x, "%s with a value of the wrong kind (it should be %s)", qname, type);
		}
		break; /* a schema PDF/A lists, not a property it has: an extension schema may still describe it */
	}
	for (int i = 0; i < x->nprops; i++)
		if (!strcmp(x->props[i].ns, uri) && !strcmp(x->props[i].name, local))
			return pa_value_ok(x, el, text, x->props[i].type, 0) ? 1 : pa_xbad(x, "%s with a value of the wrong kind (it should be %s)", qname, x->props[i].type);
	return pa_xbad(x, "%s, a property PDF/A doesn't know and no extension schema describes", qname, NULL);
}

static pa_xnode *pa_rdf(pa_xnode *root)
{
	if (root && pa_is(root, PA_RDF_NS, "RDF"))
		return root;
	if (root && pa_is(root, "adobe:ns:meta/", "xmpmeta"))
		for (pa_xnode *k = pa_xdown(root); k; k = pa_xnext(k))
			if (pa_xtag(k) && pa_is(k, PA_RDF_NS, "RDF"))
				return k;
	return NULL;
}

/* The extension schemas in a parsed packet, noted. */
static int pa_xmp_extensions(pa_xmpck *x, pa_xnode *rdf)
{
	for (pa_xnode *d = pa_xdown(rdf); d; d = pa_xnext(d))
		for (pa_xnode *p = pa_xtag(d) ? pa_xdown(d) : NULL; p; p = pa_xnext(p))
		{
			const char *tag = pa_xtag(p), *uri;
			if (tag && (uri = pa_ns(p, tag)) && !strcmp(uri, PA_EXT_NS) && !strcmp(pa_local(tag), "schemas") && !pa_ext_schemas(x, p))
				return 0;
		}
	return 1;
}

/* What an XMP packet breaks for PDF/A-`part` ("" nothing), into `why`. Extension schemas in `main` (the document's
 * packet, when checking a page's or picture's) count too. 1 when it's fine. */
static int pa_xmp_check(fz_context *ctx, const char *xmp, int part, const char *main, int strict, char *why, size_t size)
{
	pa_xmpck x = { ctx, part, why, size, NULL, 0, 0, NULL, 0, 0, strict };
	pa_xdoc *dom = NULL, *maindom = NULL;
	pa_xnode *rdf;
	const char *head = strstr(xmp, "<?xpacket");
	int ok = 1;
	why[0] = 0;
	if (head)
	{
		const char *end = strstr(head, "?>");
		size_t n = end ? (size_t)(end - head) : strlen(head);
		for (const char *a = head; a < head + n; a++)
			if ((!strncmp(a, " bytes=", 7) || !strncmp(a, " encoding=", 10)) && a < head + n)
				return pa_xbad(&x, "an XMP packet header with a bytes or encoding attribute", NULL, NULL);
	}
	fz_var(dom);
	fz_var(maindom);
	fz_try(ctx)
	{
		dom = pa_parse_xmp(ctx, xmp);
		rdf = pa_rdf(pa_xroot(dom));
		if (!rdf)
			ok = pa_xbad(&x, "XMP metadata that can't be read", NULL, NULL);
		if (ok && main && main != xmp)
		{
			pa_xnode *mrdf;
			maindom = pa_parse_xmp(ctx, main);
			mrdf = pa_rdf(pa_xroot(maindom));
			if (mrdf)
			{
				pa_xmpck m = x;
				char ignored[8];
				m.why = ignored, m.size = sizeof ignored, ignored[0] = 0;
				pa_xmp_extensions(&m, mrdf);
				x.props = m.props, x.nprops = m.nprops, x.cap = m.cap, x.types = m.types, x.ntypes = m.ntypes, x.tcap = m.tcap;
			}
		}
		if (ok)
			ok = pa_xmp_extensions(&x, rdf);
		for (pa_xnode *d = ok ? pa_xdown(rdf) : NULL; d && ok; d = pa_xnext(d))
		{
			if (!pa_xtag(d))
				continue;
			if (!pa_is(d, PA_RDF_NS, "Description"))
			{
				ok = pa_xbad(&x, "XMP metadata written in a way PDF/A doesn't take (%s)", pa_xtag(d), NULL);
				break;
			}
			for (int i = 0; ok; i++)
			{
				const char *name, *v = pa_xatt_i(d, i, &name);
				if (!v)
					break;
				if (!strncmp(name, "xmlns", 5) || !strncmp(name, "rdf:", 4) || !strncmp(name, "xml:", 4))
					continue;
				ok = pa_xprop_ok(&x, d, name, NULL, v);
			}
			for (pa_xnode *p = pa_xdown(d); p && ok; p = pa_xnext(p))
				if (pa_xtag(p))
					ok = pa_xprop_ok(&x, d, pa_xtag(p), p, NULL);
		}
	}
	fz_always(ctx)
	{
		fz_free(ctx, x.props);
		fz_free(ctx, x.types);
		pa_xdrop(ctx, maindom);
		pa_xdrop(ctx, dom);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
	return ok;
}

/* Whether the packet has property `local` of schema `uri` (prefix `qname`'s, as written) with a value of its type:
 * what may be kept when the XMP is written again. */
static int pa_xmp_has_good(fz_context *ctx, pa_xnode *rdf, int part, const char *qname)
{
	pa_xmpck x = { ctx, part, NULL, 0, NULL, 0, 0, NULL, 0, 0, 1 };
	char why[8] = "";
	x.why = why, x.size = sizeof why;
	for (pa_xnode *d = pa_xdown(rdf); d; d = pa_xnext(d))
	{
		const char *v;
		if (!pa_xtag(d) || !pa_is(d, PA_RDF_NS, "Description"))
			continue;
		if ((v = pa_xatt(d, qname)) != NULL)
			return pa_xprop_ok(&x, d, qname, NULL, v);
		for (pa_xnode *p = pa_xdown(d); p; p = pa_xnext(p))
			if (pa_xtag(p) && !strcmp(pa_xtag(p), qname))
				return pa_xprop_ok(&x, d, qname, p, NULL);
	}
	return 0;
}

/* A packet's width in bytes a character: 4 (UTF-32), 2 (UTF-16) or 1 (UTF-8), by its byte order mark or its "<". */
static int pa_xmp_width(fz_buffer *buf)
{
	const unsigned char *d = buf->data;
	if (buf->len >= 4 && ((d[0] == '<' && !d[1] && !d[2] && !d[3]) || (!d[0] && !d[1] && !d[2] && d[3] == '<') ||
			(d[0] == 0xff && d[1] == 0xfe && !d[2] && !d[3]) || (!d[0] && !d[1] && d[2] == 0xfe && d[3] == 0xff)))
		return 4;
	if (buf->len >= 2 && ((d[0] == 0xff && d[1] == 0xfe) || (d[0] == 0xfe && d[1] == 0xff) || (d[0] == '<' && !d[1]) || (!d[0] && d[1] == '<')))
		return 2;
	return 1;
}

static int pa_xmp_wide(fz_buffer *buf)
{
	return pa_xmp_width(buf) > 1;
}

/* A packet as UTF-8 text, whatever its encoding (UTF-8, -16 or -32). */
static char *pa_xmp_decode(fz_context *ctx, fz_buffer *buf)
{
	const unsigned char *d = buf->data;
	size_t n = buf->len, i = 0;
	int be, w = pa_xmp_width(buf);
	fz_buffer *out;
	char *s = NULL;
	if (w == 1)
		return buffer_to_string(ctx, buf);
	be = !d[0] || (d[0] == 0xfe && d[1] == 0xff); /* a zero first, or a big-endian byte order mark */
	if (d[0] == 0xff || d[0] == 0xfe || (w == 4 && d[2] == 0xfe))
		i = w;
	out = fz_new_buffer(ctx, n);
	fz_try(ctx)
	{
		for (; w == 4 && i + 3 < n; i += 4)
			fz_append_rune(ctx, out, be ? (d[i] << 24) | (d[i + 1] << 16) | (d[i + 2] << 8) | d[i + 3] : d[i] | (d[i + 1] << 8) | (d[i + 2] << 16) | (d[i + 3] << 24));
		for (; w == 2 && i + 1 < n; i += 2)
		{
			int c = be ? (d[i] << 8) | d[i + 1] : d[i] | (d[i + 1] << 8);
			if (c >= 0xd800 && c < 0xdc00 && i + 3 < n)
			{
				int lo = be ? (d[i + 2] << 8) | d[i + 3] : d[i + 2] | (d[i + 3] << 8);
				if (lo >= 0xdc00 && lo < 0xe000)
				{
					c = 0x10000 + ((c - 0xd800) << 10) + (lo - 0xdc00);
					i += 2;
				}
			}
			fz_append_rune(ctx, out, c);
		}
		s = buffer_to_string(ctx, out);
	}
	fz_always(ctx)
		fz_drop_buffer(ctx, out);
	fz_catch(ctx)
		fz_rethrow(ctx);
	return s;
}

static char *pa_xmp_text(fz_context *ctx, pdf_obj *md)
{
	fz_buffer *buf = pdf_load_stream(ctx, md);
	char *s = NULL;
	fz_try(ctx)
		s = pa_xmp_decode(ctx, buf);
	fz_always(ctx)
		fz_drop_buffer(ctx, buf);
	fz_catch(ctx)
		fz_rethrow(ctx);
	return s;
}

/* XMP on a page, picture or form that PDF/A-`part` can't take (or that can't be read). `strict` (fixing): or that has
 * properties Paginaut can't check. */
static int pa_xmp_foreign(fz_context *ctx, pdf_obj *md, int part, const char *main, int strict)
{
	char *s = NULL, why[8];
	int bad = 0;
	if (!pdf_is_stream(ctx, md))
		return 0;
	fz_var(s);
	fz_try(ctx)
	{
		s = pa_xmp_text(ctx, md);
		bad = !pa_xmp_check(ctx, s, part, main, strict, why, sizeof why);
	}
	fz_always(ctx)
		fz_free(ctx, s);
	fz_catch(ctx)
	{
		fz_rethrow_if(ctx, FZ_ERROR_TRYLATER);
		fz_ignore_error(ctx);
		bad = 1;
	}
	return bad;
}

/* Deletes a key from a dictionary that may not be there (MuPDF throws for those). */
static void pa_del(fz_context *ctx, pdf_obj *dict, pdf_obj *key)
{
	if (pdf_is_dict(ctx, dict))
		pdf_dict_del(ctx, dict, key);
}

/* Pages (0-based, rising) where something was found. */
typedef struct
{
	int *v;
	int n, cap;
} pa_list;

static void pa_add(fz_context *ctx, pa_list *l, int x)
{
	if (l->n && l->v[l->n - 1] >= x)
	{
		for (int i = l->n - 1; i >= 0 && l->v[i] >= x; i--)
			if (l->v[i] == x)
				return;
	}
	if (l->n == l->cap)
	{
		int cap = l->cap ? l->cap * 2 : 16;
		l->v = fz_realloc_array(ctx, l->v, cap, int);
		l->cap = cap;
	}
	l->v[l->n++] = x;
}

/* A font content uses: the codes (simple fonts) or CIDs it shows, for its widths and glyphs. */
typedef struct
{
	pdf_obj *font;       /* the font dictionary */
	pdf_font_desc *fd;   /* as loaded to draw */
	unsigned char *seen; /* drawn (rendering mode other than 3), a bit each */
	unsigned char *any;  /* shown in any mode */
	int cid;             /* Type 0: CIDs, 65536 of them; otherwise codes, 256 */
	float *t3w;          /* Type 3: each code's width from its glyph procedure (-1 none) */
	int page;
} pa_use;

typedef struct
{
	int part;
	int fix;
	int oi;          /* components of the PDF/A output intent's profile; 0 none */
	int bad_oi;      /* PDF/A output intents that differ, or one with a profile PDF/A can't take */
	int encrypted, version, xfa, need_ap;
	int scripts, actions, lzw, lzw_left, external, postscript, reference, images, transfer, transparency;
	int attachments, layers, object_meta, glyph_lists, untyped_fonts;
	int gstate;      /* graphics settings PDF/A doesn't allow (rendering intents, blend modes, halftones, overprint) */
	int content;     /* the same in page content, which isn't rewritten */
	int limits;      /* numbers, names, strings or nesting beyond PDF/A's limits */
	int boxes, big_boxes; /* page boundaries under 3 units (fixed) or over 14 400 */
	int inherited;   /* content using resources it doesn't have itself */
	int signatures;  /* signature values taken out (fixing) */
	int widths;      /* fonts whose widths don't match their programs */
	int glyphs;      /* fonts asked for glyphs they haven't got */
	int tt_encoding, tt_encoding_left; /* TrueType fonts with an encoding PDF/A doesn't allow: put right, or not */
	int cmaps;       /* CID fonts whose character collection differs from their CMap's */
	int jpx;         /* JPEG 2000 pictures PDF/A can't take as they are */
	int opm;         /* overprint mode 1 with overprinting on (fixing: mode 0; wrong where ICC-based CMYK is drawn) */
	int groups;      /* PDF/A-1: transparency groups (taken off when nothing is see-through) */
	int ocg;         /* PDF/A-1: layers (it has none) */
	int icc;         /* ICC profiles PDF/A can't take (too new, or not for colours) */
	int deep;        /* PDF/A-1: 16-bit pictures */
	int annot_kinds; /* PDF/A-1: comments of kinds it hasn't got, that have a look (kept as stamps) */
	int annot_colours; /* PDF/A-1: comment colours without an RGB output intent */
	int glyph_sets;  /* PDF/A-1: font subsets without an exact list of their glyphs */
	char action_names[160];
	pa_list gray, rgb, cmyk, font_pages, annot_types, annot_flags, annot_ap, glyph_pages, limit_pages;
	pdf_obj *fonts;  /* fonts used and not embedded */
	pdf_obj *owners; /* [where mask kind]: where device colour is used uncovered (kind 1 resources, 0 their owner,
	                  * 2 a transparency group's blending space) */
	pdf_obj *inherits; /* [owner resources]: what content without resources of its own uses */
	pdf_obj *afs;    /* file specifications some object's AF array associates */
	pdf_obj *ps_streams, *ps_alts; /* PostScript streams; those only forms' PS entries name (counted where used) */
	pdf_obj *icc_good, *icc_bad; /* ICC profiles checked (each once) */
	pdf_obj *icc_std[5];  /* the standard profile put in for each number of components (fixing: one each) */
	char *xmp;       /* the document's XMP, or NULL */
	pa_use *uses;
	int nuses, ucap;
} pa_found;

static void pa_found_drop(fz_context *ctx, pa_found *f)
{
	fz_free(ctx, f->gray.v);
	fz_free(ctx, f->rgb.v);
	fz_free(ctx, f->cmyk.v);
	fz_free(ctx, f->font_pages.v);
	fz_free(ctx, f->annot_types.v);
	fz_free(ctx, f->annot_flags.v);
	fz_free(ctx, f->annot_ap.v);
	fz_free(ctx, f->glyph_pages.v);
	fz_free(ctx, f->limit_pages.v);
	pdf_drop_obj(ctx, f->fonts);
	pdf_drop_obj(ctx, f->owners);
	pdf_drop_obj(ctx, f->inherits);
	pdf_drop_obj(ctx, f->afs);
	pdf_drop_obj(ctx, f->ps_streams);
	pdf_drop_obj(ctx, f->ps_alts);
	pdf_drop_obj(ctx, f->icc_good);
	pdf_drop_obj(ctx, f->icc_bad);
	for (int i = 0; i < 5; i++)
		pdf_drop_obj(ctx, f->icc_std[i]);
	fz_free(ctx, f->xmp);
	for (int i = 0; i < f->nuses; i++)
	{
		pdf_drop_obj(ctx, f->uses[i].font);
		pdf_drop_font(ctx, f->uses[i].fd);
		fz_free(ctx, f->uses[i].seen);
		fz_free(ctx, f->uses[i].any);
		fz_free(ctx, f->uses[i].t3w);
	}
	fz_free(ctx, f->uses);
}

static void pa_note_action(pa_found *f, const char *name)
{
	size_t n = strlen(f->action_names);
	if (strstr(f->action_names, name) || n + strlen(name) + 3 >= sizeof f->action_names)
		return;
	if (n)
		strcat(f->action_names, ", ");
	strcat(f->action_names, name);
}

/* Which device colour spaces (PA_*) a colour space ends in: through Indexed bases, Separation and DeviceN
 * alternates, and uncoloured patterns' underlying spaces. */
static int pa_family(fz_context *ctx, pdf_obj *cs, int depth)
{
	pdf_obj *first;
	if (depth > 8 || !cs)
		return 0;
	if (pdf_is_name(ctx, cs))
	{
		const char *n = pdf_to_name(ctx, cs);
		if (!strcmp(n, "DeviceGray") || !strcmp(n, "G"))
			return PA_GRAY;
		if (!strcmp(n, "DeviceRGB") || !strcmp(n, "RGB"))
			return PA_RGB;
		if (!strcmp(n, "DeviceCMYK") || !strcmp(n, "CMYK"))
			return PA_CMYK;
		return 0;
	}
	if (!pdf_is_array(ctx, cs))
		return 0;
	first = pdf_array_get(ctx, cs, 0);
	if (pdf_name_eq(ctx, first, PDF_NAME(Indexed)) || pdf_name_eq(ctx, first, PDF_NAME(I)) || pdf_name_eq(ctx, first, PDF_NAME(Pattern)))
		return pa_family(ctx, pdf_array_get(ctx, cs, 1), depth + 1);
	if (pdf_name_eq(ctx, first, PDF_NAME(Separation)) || pdf_name_eq(ctx, first, PDF_NAME(DeviceN)))
		return pa_family(ctx, pdf_array_get(ctx, cs, 2), depth + 1);
	return 0;
}

static int pa_font_embedded(fz_context *ctx, pdf_obj *font)
{
	pdf_obj *desc;
	if (pdf_name_eq(ctx, pdf_dict_get(ctx, font, PDF_NAME(Subtype)), PDF_NAME(Type3)))
		return 1;
	if (pdf_name_eq(ctx, pdf_dict_get(ctx, font, PDF_NAME(Subtype)), PDF_NAME(Type0)))
		font = pdf_array_get(ctx, pdf_dict_get(ctx, font, PDF_NAME(DescendantFonts)), 0);
	desc = pdf_dict_get(ctx, font, PDF_NAME(FontDescriptor));
	/* A font file that isn't a stream (a broken reference) embeds nothing. */
	return pdf_is_stream(ctx, pdf_dict_get(ctx, desc, PDF_NAME(FontFile))) || pdf_is_stream(ctx, pdf_dict_get(ctx, desc, PDF_NAME(FontFile2))) ||
		pdf_is_stream(ctx, pdf_dict_get(ctx, desc, PDF_NAME(FontFile3)));
}

/* The content processor: fonts and device colours as content uses them. */
typedef struct
{
	pdf_processor super;
	pdf_document *doc;
	pa_found *f;
	int page;
	pdf_obj *owner;   /* the page, form, pattern, appearance or Type 3 font whose content is being read */
	pdf_obj *inherit; /* that owner, when it has no resources of its own (it uses its caller's) */
	int cur;          /* the font in use (f->uses), or -1 */
	int render;       /* text rendering mode */
	int depth;        /* q nesting */
	int saved[32][2]; /* rendering modes and fonts saved by q */
	int uncoloured;   /* in a Type 3 glyph that takes its colour from the text (d1): colours don't count */
	float t3wx;       /* a Type 3 glyph's width, from d0 or d1 */
} pa_proc;

static void pa_colour(fz_context *ctx, pa_proc *p, int fam)
{
	pa_found *f = p->f;
	pdf_resource_stack *rs = p->super.rstack;
	/* Default colour spaces count from the resources of the content using them (not a page's, inside a form). */
	pdf_obj *spaces = pdf_dict_get(ctx, rs ? rs->resources : NULL, PDF_NAME(ColorSpace)), *where, *entry;
	int missing = 0, kind, n;
	if (!fam || p->uncoloured)
		return;
	if ((fam & PA_GRAY) && !f->oi && !pdf_dict_gets(ctx, spaces, "DefaultGray"))
		missing |= PA_GRAY;
	if ((fam & PA_RGB) && f->oi != 3 && !pdf_dict_gets(ctx, spaces, "DefaultRGB"))
		missing |= PA_RGB;
	if ((fam & PA_CMYK) && f->oi != 4 && !pdf_dict_gets(ctx, spaces, "DefaultCMYK"))
		missing |= PA_CMYK;
	if (!missing)
		return;
	if (missing & PA_GRAY)
		pa_add(ctx, &f->gray, p->page);
	if (missing & PA_RGB)
		pa_add(ctx, &f->rgb, p->page);
	if (missing & PA_CMYK)
		pa_add(ctx, &f->cmyk, p->page);
	/* Where a default colour space would cover it: the resources in use, or (none) their owner. */
	where = rs && rs->resources ? rs->resources : p->owner;
	kind = rs && rs->resources ? 1 : 0;
	if (!where)
		return;
	n = pdf_array_len(ctx, f->owners);
	for (int i = 0; i < n; i++)
	{
		entry = pdf_array_get(ctx, f->owners, i);
		if (pdf_resolve_indirect(ctx, pdf_array_get(ctx, entry, 0)) == pdf_resolve_indirect(ctx, where))
		{
			pdf_array_put_int(ctx, entry, 1, pdf_array_get_int(ctx, entry, 1) | missing);
			return;
		}
	}
	entry = pdf_array_push_array(ctx, f->owners, 3);
	pdf_array_push(ctx, entry, where);
	pdf_array_push_int(ctx, entry, missing);
	pdf_array_push_int(ctx, entry, kind);
}

static void pa_uses_resources(fz_context *ctx, pa_proc *p)
{
	pdf_obj *res = p->super.rstack ? p->super.rstack->resources : NULL, *list = p->f->inherits;
	if (!p->inherit || !res)
		return;
	for (int i = 0; i < pdf_array_len(ctx, list); i++)
		if (pdf_resolve_indirect(ctx, pdf_array_get(ctx, pdf_array_get(ctx, list, i), 0)) == pdf_resolve_indirect(ctx, p->inherit))
			return;
	list = pdf_array_push_array(ctx, list, 2);
	pdf_array_push(ctx, list, p->inherit);
	pdf_array_push(ctx, list, res);
	p->f->inherited++;
}

/* A transparency group's blending colour space: device colours there need the output intent to cover them. */
static void pa_group(fz_context *ctx, pa_proc *p, pdf_obj *owner)
{
	pa_found *f = p->f;
	pdf_obj *g = pdf_dict_get(ctx, owner, PDF_NAME(Group)), *entry;
	int fam, missing;
	if (!pdf_name_eq(ctx, pdf_dict_get(ctx, g, PDF_NAME(S)), PDF_NAME(Transparency)))
		return;
	fam = pa_family(ctx, pdf_dict_get(ctx, g, PDF_NAME(CS)), 0);
	missing = fam & ((f->oi ? 0 : PA_GRAY) | (f->oi != 3 ? PA_RGB : 0) | (f->oi != 4 ? PA_CMYK : 0));
	if (!missing)
		return;
	pa_add(ctx, missing & PA_GRAY ? &f->gray : missing & PA_RGB ? &f->rgb : &f->cmyk, p->page);
	for (int i = 0; i < pdf_array_len(ctx, f->owners); i++)
		if (pdf_resolve_indirect(ctx, pdf_array_get(ctx, pdf_array_get(ctx, f->owners, i), 0)) == pdf_resolve_indirect(ctx, owner) &&
			pdf_array_get_int(ctx, pdf_array_get(ctx, f->owners, i), 2) == 2)
			return;
	entry = pdf_array_push_array(ctx, f->owners, 3);
	pdf_array_push(ctx, entry, owner);
	pdf_array_push_int(ctx, entry, missing);
	pdf_array_push_int(ctx, entry, 2);
}

static int pa_named(fz_context *ctx, pa_proc *p, const char *name)
{
	if (!name)
		return 0;
	if (!strcmp(name, "DeviceGray") || !strcmp(name, "G"))
		return PA_GRAY;
	if (!strcmp(name, "DeviceRGB") || !strcmp(name, "RGB"))
		return PA_RGB;
	if (!strcmp(name, "DeviceCMYK") || !strcmp(name, "CMYK"))
		return PA_CMYK;
	if (!strcmp(name, "Pattern"))
		return 0;
	pa_uses_resources(ctx, p);
	return pa_family(ctx, pdf_lookup_resource(ctx, p->super.rstack, PDF_NAME(ColorSpace), name), 0);
}

static void pa_contents(fz_context *ctx, pa_proc *p, pdf_obj *owner, pdf_obj *res, pdf_obj *stm)
{
	pdf_obj *saved = p->owner, *saved_inherit = p->inherit;
	int cur = p->cur, render = p->render, depth = p->depth;
	if (pdf_mark_obj(ctx, owner))
		return;
	fz_try(ctx)
	{
		p->owner = owner;
		p->depth = 0; /* nesting is counted in each content stream */
		/* A page's resources may come from the page tree (noted by the caller); anything else without its own uses
		 * its caller's. */
		p->inherit = !res && !pdf_name_eq(ctx, pdf_dict_get(ctx, owner, PDF_NAME(Type)), PDF_NAME(Page)) ? owner : NULL;
		if (!res && p->super.rstack)
			res = p->super.rstack->resources;
		pa_group(ctx, p, owner);
		pdf_process_contents(ctx, &p->super, p->doc, res, stm, NULL, NULL);
	}
	fz_always(ctx)
	{
		p->owner = saved;
		p->inherit = saved_inherit;
		p->cur = cur, p->render = render, p->depth = depth;
		pdf_unmark_obj(ctx, owner);
	}
	fz_catch(ctx)
	{
		fz_rethrow_if(ctx, FZ_ERROR_TRYLATER);
		fz_ignore_error(ctx); /* damaged content: what was read counts */
	}
}

static void pa_pattern(fz_context *ctx, pa_proc *p, const char *name)
{
	pdf_obj *pat = pdf_lookup_resource(ctx, p->super.rstack, PDF_NAME(Pattern), name);
	pa_uses_resources(ctx, p);
	if (pdf_dict_get_int(ctx, pat, PDF_NAME(PatternType)) == 2)
		pa_colour(ctx, p, pa_family(ctx, pdf_dict_getp(ctx, pat, "Shading/ColorSpace"), 0));
	else if (pdf_is_stream(ctx, pat))
		pa_contents(ctx, p, pat, pdf_dict_get(ctx, pat, PDF_NAME(Resources)), pat);
}

static void pa_op_g(fz_context *ctx, pdf_processor *proc, float g) { (void)g; pa_colour(ctx, (pa_proc *)proc, PA_GRAY); }
static void pa_op_rgb(fz_context *ctx, pdf_processor *proc, float r, float g, float b) { (void)r; (void)g; (void)b; pa_colour(ctx, (pa_proc *)proc, PA_RGB); }
static void pa_op_cmyk(fz_context *ctx, pdf_processor *proc, float c, float m, float y, float k) { (void)c; (void)m; (void)y; (void)k; pa_colour(ctx, (pa_proc *)proc, PA_CMYK); }
static void pa_op_cs(fz_context *ctx, pdf_processor *proc, const char *name, fz_colorspace *cs) { (void)cs; pa_colour(ctx, (pa_proc *)proc, pa_named(ctx, (pa_proc *)proc, name)); }
static void pa_op_sc_pattern(fz_context *ctx, pdf_processor *proc, const char *name, pdf_pattern *pat, int n, float *color) { (void)pat; (void)n; (void)color; pa_pattern(ctx, (pa_proc *)proc, name); }
static void pa_op_sc_shade(fz_context *ctx, pdf_processor *proc, const char *name, fz_shade *shade) { (void)shade; pa_pattern(ctx, (pa_proc *)proc, name); }

static void pa_op_sh(fz_context *ctx, pdf_processor *proc, const char *name, fz_shade *shade)
{
	pa_proc *p = (pa_proc *)proc;
	(void)shade;
	pa_uses_resources(ctx, p);
	pa_colour(ctx, p, pa_family(ctx, pdf_dict_get(ctx, pdf_lookup_resource(ctx, p->super.rstack, PDF_NAME(Shading), name), PDF_NAME(ColorSpace)), 0));
}

static void pa_op_BI(fz_context *ctx, pdf_processor *proc, fz_image *image, const char *csname)
{
	pa_proc *p = (pa_proc *)proc;
	fz_compressed_buffer *cb = fz_compressed_image_buffer(ctx, image);
	pa_colour(ctx, p, pa_named(ctx, p, csname));
	/* An inline picture is part of the content (not rewritten): what PDF/A forbids in one stays. */
	if (image->interpolate || (cb && cb->params.type == FZ_IMAGE_LZW))
		p->f->content++;
}

static void pa_op_Do_image(fz_context *ctx, pdf_processor *proc, const char *name, fz_image *image)
{
	pa_proc *p = (pa_proc *)proc;
	pdf_obj *img = pdf_lookup_resource(ctx, p->super.rstack, PDF_NAME(XObject), name);
	(void)image;
	pa_uses_resources(ctx, p);
	if (!pdf_dict_get_bool(ctx, img, PDF_NAME(ImageMask)))
		pa_colour(ctx, p, pa_family(ctx, pdf_dict_get(ctx, img, PDF_NAME(ColorSpace)), 0));
	pa_group(ctx, p, img);
}

static void pa_op_Do_form(fz_context *ctx, pdf_processor *proc, const char *name, pdf_obj *form)
{
	pa_found *f = ((pa_proc *)proc)->f;
	(void)name;
	if (!f->fix && (pdf_dict_gets(ctx, form, "Subtype2") || pdf_dict_get(ctx, form, PDF_NAME(PS))))
		f->postscript++;
	pa_uses_resources(ctx, (pa_proc *)proc);
	pa_contents(ctx, (pa_proc *)proc, form, pdf_xobject_resources(ctx, form), form);
}

static void pa_op_gs_begin(fz_context *ctx, pdf_processor *proc, const char *name, pdf_obj *gs)
{
	(void)name;
	(void)gs;
	pa_uses_resources(ctx, (pa_proc *)proc);
}

static void pa_op_ri(fz_context *ctx, pdf_processor *proc, const char *intent)
{
	if (strcmp(intent, "RelativeColorimetric") && strcmp(intent, "AbsoluteColorimetric") && strcmp(intent, "Perceptual") && strcmp(intent, "Saturation"))
		((pa_proc *)proc)->f->content++;
}

static void pa_op_q(fz_context *ctx, pdf_processor *proc)
{
	pa_proc *p = (pa_proc *)proc;
	(void)ctx;
	if (p->depth < (int)nelem(p->saved))
		p->saved[p->depth][0] = p->render, p->saved[p->depth][1] = p->cur;
	/* PDF/A-1 and -2 allow 28 levels of q. */
	if (++p->depth == 29)
	{
		p->f->limits++;
		pa_add(ctx, &p->f->limit_pages, p->page);
	}
}

static void pa_op_Q(fz_context *ctx, pdf_processor *proc)
{
	pa_proc *p = (pa_proc *)proc;
	(void)ctx;
	if (p->depth > 0 && --p->depth < (int)nelem(p->saved))
		p->render = p->saved[p->depth][0], p->cur = p->saved[p->depth][1];
}

static void pa_op_Tr(fz_context *ctx, pdf_processor *proc, int render)
{
	(void)ctx;
	((pa_proc *)proc)->render = render;
}

static void pa_op_d0(fz_context *ctx, pdf_processor *proc, float wx, float wy)
{
	(void)ctx;
	(void)wy;
	((pa_proc *)proc)->t3wx = wx;
}

static void pa_op_d1(fz_context *ctx, pdf_processor *proc, float wx, float wy, float llx, float lly, float urx, float ury)
{
	pa_proc *p = (pa_proc *)proc;
	(void)ctx;
	(void)wy, (void)llx, (void)lly, (void)urx, (void)ury;
	p->t3wx = wx;
	p->uncoloured = 1;
}

/* Text shown with the current font: its codes (or CIDs) noted. */
static void pa_show(fz_context *ctx, pa_proc *p, unsigned char *s, size_t len)
{
	pa_use *u;
	unsigned char *e = s + len;
	if (p->cur < 0)
		return;
	u = &p->f->uses[p->cur];
	if (len > 32767)
	{
		p->f->limits++;
		pa_add(ctx, &p->f->limit_pages, p->page);
	}
	while (s < e)
	{
		unsigned int cpt = *s;
		int n = 1, code = *s;
		if (u->cid)
		{
			n = pdf_decode_cmap(u->fd->encoding, s, e, &cpt);
			code = pdf_lookup_cmap(u->fd->encoding, cpt);
			if (n <= 0)
				n = 1;
		}
		if (code >= 0 && code < (u->cid ? 65536 : 256))
		{
			u->any[code >> 3] |= 1 << (code & 7);
			if (p->render != 3)
				u->seen[code >> 3] |= 1 << (code & 7);
		}
		s += n;
	}
}

static void pa_op_Tj(fz_context *ctx, pdf_processor *proc, char *str, size_t len) { pa_show(ctx, (pa_proc *)proc, (unsigned char *)str, len); }
static void pa_op_squote(fz_context *ctx, pdf_processor *proc, char *str, size_t len) { pa_show(ctx, (pa_proc *)proc, (unsigned char *)str, len); }

static void pa_op_dquote(fz_context *ctx, pdf_processor *proc, float aw, float ac, char *str, size_t len)
{
	(void)aw;
	(void)ac;
	pa_show(ctx, (pa_proc *)proc, (unsigned char *)str, len);
}

static void pa_op_TJ(fz_context *ctx, pdf_processor *proc, pdf_obj *array)
{
	for (int i = 0; i < pdf_array_len(ctx, array); i++)
	{
		pdf_obj *item = pdf_array_get(ctx, array, i);
		if (pdf_is_string(ctx, item))
			pa_show(ctx, (pa_proc *)proc, (unsigned char *)pdf_to_str_buf(ctx, item), pdf_to_str_len(ctx, item));
	}
}

/* A Type 3 font's glyph procedures for the codes its encoding names: their colours, and their widths noted. */
static void pa_type3(fz_context *ctx, pa_proc *p, pdf_obj *font, int use)
{
	pdf_obj *procs = pdf_dict_get(ctx, font, PDF_NAME(CharProcs)), *diff = pdf_dict_getp(ctx, font, "Encoding/Differences");
	pdf_obj *res = pdf_dict_get(ctx, font, PDF_NAME(Resources));
	const char *names[256] = { 0 };
	int code = 0, uncoloured = p->uncoloured;
	for (int i = 0; i < pdf_array_len(ctx, diff); i++)
	{
		pdf_obj *item = pdf_array_get(ctx, diff, i);
		if (pdf_is_int(ctx, item))
			code = pdf_to_int(ctx, item);
		else if (pdf_is_name(ctx, item) && code >= 0 && code < 256)
			names[code++] = pdf_to_name(ctx, item);
	}
	for (int c = 0; c < 256; c++)
	{
		pdf_obj *proc = names[c] ? pdf_dict_gets(ctx, procs, names[c]) : NULL;
		/* Glyphs can use fonts too: f->uses may move. */
		p->f->uses[use].t3w[c] = -1;
		if (!pdf_is_stream(ctx, proc))
			continue;
		p->uncoloured = 0;
		p->t3wx = 0;
		pa_contents(ctx, p, font, res, proc);
		p->f->uses[use].t3w[c] = p->t3wx;
	}
	p->uncoloured = uncoloured;
}

static void pa_op_Tf(fz_context *ctx, pdf_processor *proc, const char *name, pdf_font_desc *font, float size)
{
	pa_proc *p = (pa_proc *)proc;
	pa_found *f = p->f;
	pdf_obj *obj = pdf_lookup_resource(ctx, p->super.rstack, PDF_NAME(Font), name);
	int n, i;
	(void)size;
	p->cur = -1;
	if (!obj || !font)
		return;
	pa_uses_resources(ctx, p);
	/* The font's use, noted for its widths and glyphs. */
	for (i = 0; i < f->nuses; i++)
		if (pdf_resolve_indirect(ctx, f->uses[i].font) == pdf_resolve_indirect(ctx, obj))
			break;
	if (i == f->nuses)
	{
		pa_use *u;
		int t3 = pdf_name_eq(ctx, pdf_dict_get(ctx, obj, PDF_NAME(Subtype)), PDF_NAME(Type3));
		if (f->nuses == f->ucap)
		{
			int cap = f->ucap ? f->ucap * 2 : 16;
			f->uses = fz_realloc_array(ctx, f->uses, cap, pa_use);
			f->ucap = cap;
		}
		u = &f->uses[f->nuses];
		memset(u, 0, sizeof *u);
		u->cid = pdf_name_eq(ctx, pdf_dict_get(ctx, obj, PDF_NAME(Subtype)), PDF_NAME(Type0));
		u->page = p->page;
		u->seen = fz_calloc(ctx, u->cid ? 8192 : 32, 1);
		fz_try(ctx)
		{
			u->any = fz_calloc(ctx, u->cid ? 8192 : 32, 1);
			if (t3)
				u->t3w = fz_malloc_array(ctx, 256, float);
		}
		fz_catch(ctx)
		{
			fz_free(ctx, u->any);
			fz_free(ctx, u->seen);
			fz_rethrow(ctx);
		}
		u->font = pdf_keep_obj(ctx, obj);
		u->fd = pdf_keep_font(ctx, font);
		f->nuses++;
		if (t3)
			pa_type3(ctx, p, obj, i);
	}
	p->cur = i;
	if (pa_font_embedded(ctx, obj))
		return;
	pa_add(ctx, &p->f->font_pages, p->page);
	n = pdf_array_len(ctx, p->f->fonts);
	for (int i = 0; i < n; i++)
		if (pdf_resolve_indirect(ctx, pdf_array_get(ctx, p->f->fonts, i)) == pdf_resolve_indirect(ctx, obj))
			return;
	pdf_array_push(ctx, p->f->fonts, obj);
}

/* An annotation's normal appearance: one stream, or one per state. */
static void pa_appearance(fz_context *ctx, pa_proc *p, pdf_obj *annot)
{
	pdf_obj *n = pdf_dict_getp(ctx, annot, "AP/N");
	if (pdf_is_stream(ctx, n))
		pa_contents(ctx, p, n, pdf_xobject_resources(ctx, n), n);
	else if (pdf_is_dict(ctx, n))
		for (int i = 0; i < pdf_dict_len(ctx, n); i++)
		{
			pdf_obj *s = pdf_dict_get_val(ctx, n, i);
			if (pdf_is_stream(ctx, s))
				pa_contents(ctx, p, s, pdf_xobject_resources(ctx, s), s);
		}
}

/* Page boundaries: PDF/A wants each between 3 and 14 400 units across. Tiny ones are widened (fixing); big ones
 * can't be made smaller without scaling the page. */
static void pa_boxes(fz_context *ctx, pa_found *f, pdf_obj *page, int i)
{
	pdf_obj *keys[] = { PDF_NAME(MediaBox), PDF_NAME(CropBox), PDF_NAME(BleedBox), PDF_NAME(TrimBox), PDF_NAME(ArtBox) };
	for (size_t k = 0; k < nelem(keys); k++)
	{
		pdf_obj *key = keys[k], *box = pdf_dict_get_inheritable(ctx, page, key);
		fz_rect r = pdf_to_rect(ctx, box);
		float w = r.x1 - r.x0, h = r.y1 - r.y0;
		if (box && (w < 3 || h < 3))
		{
			f->boxes++;
			if (f->fix)
			{
				if (w < 3)
					r.x0 -= (3 - w) / 2, r.x1 = r.x0 + 3;
				if (h < 3)
					r.y0 -= (3 - h) / 2, r.y1 = r.y0 + 3;
				pdf_dict_put_rect(ctx, page, key, r);
			}
		}
		else if (box && (w > 14400 || h > 14400))
		{
			f->big_boxes++;
			pa_add(ctx, &f->limit_pages, i);
		}
	}
}

/* Runs every page's content and annotation appearances through the processor. */
static pa_proc *pa_new_proc(fz_context *ctx, pdf_document *doc, pa_found *f)
{
	pa_proc *p = pdf_new_processor(ctx, sizeof *p);
	p->super.usage = "Print";
	p->super.op_G = p->super.op_g = pa_op_g;
	p->super.op_RG = p->super.op_rg = pa_op_rgb;
	p->super.op_K = p->super.op_k = pa_op_cmyk;
	p->super.op_CS = p->super.op_cs = pa_op_cs;
	p->super.op_SC_pattern = p->super.op_sc_pattern = pa_op_sc_pattern;
	p->super.op_SC_shade = p->super.op_sc_shade = pa_op_sc_shade;
	p->super.op_sh = pa_op_sh;
	p->super.op_BI = pa_op_BI;
	p->super.op_Do_image = pa_op_Do_image;
	p->super.op_Do_form = pa_op_Do_form;
	p->super.op_Tf = pa_op_Tf;
	p->super.op_gs_begin = pa_op_gs_begin;
	p->super.op_ri = pa_op_ri;
	p->super.op_q = pa_op_q;
	p->super.op_Q = pa_op_Q;
	p->super.op_Tr = pa_op_Tr;
	p->super.op_d0 = pa_op_d0;
	p->super.op_d1 = pa_op_d1;
	p->super.op_Tj = pa_op_Tj;
	p->super.op_TJ = pa_op_TJ;
	p->super.op_squote = pa_op_squote;
	p->super.op_dquote = pa_op_dquote;
	p->doc = doc;
	p->f = f;
	p->cur = -1;
	return p;
}

static void pa_scan(fz_context *ctx, pdf_document *doc, pa_found *f)
{
	pa_proc *p = pa_new_proc(ctx, doc, f);
	fz_try(ctx)
	{
		int n = pdf_count_pages(ctx, doc);
		for (int i = 0; i < n; i++)
		{
			pdf_obj *po = pdf_lookup_page_obj(ctx, doc, i), *annots = pdf_dict_get(ctx, po, PDF_NAME(Annots));
			pdf_obj *res = pdf_dict_get_inheritable(ctx, po, PDF_NAME(Resources));
			p->page = i;
			p->cur = -1;
			p->render = 0;
			p->depth = 0;
			/* Resources from the page tree: PDF/A wants them on the page. */
			if (!pdf_dict_get(ctx, po, PDF_NAME(Resources)) && pdf_dict_len(ctx, res) > 0)
			{
				pdf_obj *entry = pdf_array_push_array(ctx, f->inherits, 2);
				pdf_array_push(ctx, entry, po);
				pdf_array_push(ctx, entry, res);
				f->inherited++;
			}
			pa_boxes(ctx, f, po, i);
			pa_contents(ctx, p, po, res, pdf_dict_get(ctx, po, PDF_NAME(Contents)));
			for (int k = 0; k < pdf_array_len(ctx, annots); k++)
				pa_appearance(ctx, p, pdf_array_get(ctx, annots, k));
		}
		pdf_close_processor(ctx, &p->super);
	}
	fz_always(ctx)
		pdf_drop_processor(ctx, &p->super);
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* ---- PDF/A-1's glyph lists: CharSet for Type 1 subsets, CIDSet for CIDFont subsets, exact */

static int pa_is_subset(fz_context *ctx, pdf_obj *font)
{
	const char *name = pdf_dict_get_name(ctx, font, PDF_NAME(BaseFont));
	pdf_obj *sub = pdf_dict_get(ctx, font, PDF_NAME(Subtype));
	if (!(pdf_name_eq(ctx, sub, PDF_NAME(Type1)) || pdf_name_eq(ctx, sub, PDF_NAME(MMType1)) || pdf_name_eq(ctx, sub, PDF_NAME(CIDFontType0)) ||
			pdf_name_eq(ctx, sub, PDF_NAME(CIDFontType2))))
		return 0;
	for (int i = 0; i < 6; i++)
		if (name[i] < 'A' || name[i] > 'Z')
			return 0;
	return name[6] == '+';
}

static fz_font *pa_program(fz_context *ctx, pdf_obj *font);

/* The glyph list a subset's descriptor should have, written (fixing) or compared. */
static void pa_glyph_set(fz_context *ctx, pdf_document *doc, pa_found *f, pdf_obj *font)
{
	pdf_obj *desc = pdf_dict_get(ctx, font, PDF_NAME(FontDescriptor)), *map = pdf_dict_get(ctx, font, PDF_NAME(CIDToGIDMap));
	int cid = !pdf_name_eq(ctx, pdf_dict_get(ctx, font, PDF_NAME(Subtype)), PDF_NAME(Type1)) && !pdf_name_eq(ctx, pdf_dict_get(ctx, font, PDF_NAME(Subtype)), PDF_NAME(MMType1));
	fz_font *prog = NULL;
	fz_buffer *want = NULL, *have = NULL, *gmap = NULL;
	fz_var(prog);
	fz_var(want);
	fz_var(have);
	fz_var(gmap);
	if (!pdf_is_dict(ctx, desc))
		return;
	fz_try(ctx)
	{
		FT_Face face;
		int same;
		prog = pa_program(ctx, font);
		if (!prog || !(face = fz_font_ft_face(ctx, prog)))
			break;
		want = fz_new_buffer(ctx, 256);
		if (!cid)
		{
			/* "/name/name...", every glyph but .notdef */
			for (int g = 0; g < face->num_glyphs; g++)
			{
				char name[64];
				int err;
				fz_ft_lock(ctx); /* also points FreeType's allocator at this context */
				err = FT_Get_Glyph_Name(face, g, name, sizeof name);
				fz_ft_unlock(ctx);
				if (err || !name[0] || !strcmp(name, ".notdef"))
					continue;
				fz_append_printf(ctx, want, "/%s", name);
			}
			if (pdf_is_string(ctx, pdf_dict_gets(ctx, desc, "CharSet")))
			{
				pdf_obj *cs = pdf_dict_gets(ctx, desc, "CharSet");
				have = fz_new_buffer_from_copied_data(ctx, (const unsigned char *)pdf_to_str_buf(ctx, cs), pdf_to_str_len(ctx, cs));
			}
		}
		else
		{
			/* Written where there's none: a bit for each CID with an outline in the program (high bit first), CID 0
			 * included; the CIDs text draws are added after the content scan. FreeType takes a CID-keyed CFF font's
			 * CIDs as its glyph indices, and refuses the ones it hasn't got. */
			unsigned char *bits;
			int maxcid, n, keyed = FT_IS_CID_KEYED(face) != 0;
			if (pdf_is_stream(ctx, map))
				gmap = pdf_load_stream(ctx, map);
			maxcid = gmap && !keyed ? (int)(gmap->len / 2) - 1 : face->num_glyphs - 1;
			maxcid = fz_clampi(maxcid, 0, 65535);
			n = maxcid / 8 + 1;
			bits = fz_calloc(ctx, n, 1);
			fz_try(ctx)
			{
				for (int c = 0; c <= maxcid; c++)
				{
					int g = c, present = c == 0;
					/* A map shorter than it should be (even empty) maps what it leaves out to nothing. */
					if (gmap && !keyed)
						g = 2 * (size_t)c + 1 < gmap->len ? (gmap->data[2 * c] << 8) | gmap->data[2 * c + 1] : 0;
					if (!present && g > 0 && g < face->num_glyphs)
					{
						fz_ft_lock(ctx); /* also points FreeType's allocator at this context */
						present = !FT_Load_Glyph(face, g, FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING) && face->glyph->outline.n_contours > 0;
						fz_ft_unlock(ctx);
					}
					if (present)
						bits[c >> 3] |= 0x80 >> (c & 7);
				}
				fz_append_data(ctx, want, bits, n);
			}
			fz_always(ctx)
				fz_free(ctx, bits);
			fz_catch(ctx)
				fz_rethrow(ctx);
			if (pdf_is_stream(ctx, pdf_dict_gets(ctx, desc, "CIDSet")))
				have = pdf_load_stream(ctx, pdf_dict_gets(ctx, desc, "CIDSet"));
		}
		if (have && !cid)
			same = have->len > 0; /* naming the glyphs drawn: checked after the content scan */
		else if (have)
			same = have->len > 0; /* listing the glyphs drawn: checked after the content scan */
		else
			same = 0;
		if (!same)
		{
			f->glyph_sets++;
			if (f->fix && !cid)
				pdf_dict_puts_drop(ctx, desc, "CharSet", pdf_new_string(ctx, (const char *)want->data, want->len));
			else if (f->fix)
			{
				pdf_obj *sd = pdf_new_dict(ctx, doc, 1), *ref = NULL;
				fz_try(ctx)
				{
					ref = pdf_add_stream(ctx, doc, want, sd, 0);
					pdf_dict_puts(ctx, desc, "CIDSet", ref);
				}
				fz_always(ctx)
				{
					pdf_drop_obj(ctx, ref);
					pdf_drop_obj(ctx, sd);
				}
				fz_catch(ctx)
					fz_rethrow(ctx);
			}
		}
	}
	fz_always(ctx)
	{
		fz_drop_buffer(ctx, gmap);
		fz_drop_buffer(ctx, have);
		fz_drop_buffer(ctx, want);
		fz_drop_font(ctx, prog);
	}
	fz_catch(ctx)
	{
		fz_rethrow_if(ctx, FZ_ERROR_TRYLATER);
		fz_ignore_error(ctx); /* a program FreeType can't read: checked as it is */
	}
}

/* ---- fonts as content uses them */

/* A font's program as a fresh font (one MuPDF loaded to draw goes by the PDF's widths), or NULL. */
static fz_font *pa_program(fz_context *ctx, pdf_obj *font)
{
	pdf_obj *desc, *file;
	fz_buffer *buf;
	fz_font *prog = NULL;
	if (pdf_name_eq(ctx, pdf_dict_get(ctx, font, PDF_NAME(Subtype)), PDF_NAME(Type0)))
		font = pdf_array_get(ctx, pdf_dict_get(ctx, font, PDF_NAME(DescendantFonts)), 0);
	desc = pdf_dict_get(ctx, font, PDF_NAME(FontDescriptor));
	file = pdf_dict_get(ctx, desc, PDF_NAME(FontFile));
	if (!file)
		file = pdf_dict_get(ctx, desc, PDF_NAME(FontFile2));
	if (!file)
		file = pdf_dict_get(ctx, desc, PDF_NAME(FontFile3));
	if (!pdf_is_stream(ctx, file))
		return NULL;
	buf = pdf_load_stream(ctx, file);
	fz_try(ctx)
		prog = fz_new_font_from_buffer(ctx, NULL, buf, 0, 0);
	fz_always(ctx)
		fz_drop_buffer(ctx, buf);
	fz_catch(ctx)
	{
		fz_rethrow_if(ctx, FZ_ERROR_TRYLATER);
		fz_ignore_error(ctx);
		prog = NULL;
	}
	return prog;
}

#define PA_BIT(map, i) ((map)[(i) >> 3] & (1 << ((i) & 7)))

/* A simple font's Widths again over `first`..`last`: `want` where set (>= 0), the old width otherwise. */
static void pa_put_widths(fz_context *ctx, pdf_document *doc, pdf_obj *font, int first, int last, const int *want)
{
	pdf_obj *old, *w;
	int ofirst = pdf_dict_get_int(ctx, font, PDF_NAME(FirstChar));
	/* `want` has the 256 codes a simple font can have: never read outside them. */
	first = fz_clampi(first, 0, 255);
	last = fz_clampi(last, first, 255);
	old = pdf_dict_get(ctx, font, PDF_NAME(Widths));
	w = pdf_new_array(ctx, doc, last - first + 1);
	fz_try(ctx)
	{
		for (int c = first; c <= last; c++)
			pdf_array_push_int(ctx, w, want[c] >= 0 ? want[c] : c >= ofirst && c - ofirst < pdf_array_len(ctx, old) ? pdf_array_get_int(ctx, old, c - ofirst) : 0);
		pdf_dict_put_int(ctx, font, PDF_NAME(FirstChar), first);
		pdf_dict_put_int(ctx, font, PDF_NAME(LastChar), last);
		pdf_dict_put(ctx, font, PDF_NAME(Widths), w);
	}
	fz_always(ctx)
		pdf_drop_obj(ctx, w);
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* A CIDFont's W again: its widths as loaded, with `want` (>= 0) for the CIDs it's set for. */
static void pa_put_cid_widths(fz_context *ctx, pdf_document *doc, pdf_obj *cidfont, pdf_font_desc *fd, const int *want)
{
	pdf_obj *w = pdf_new_array(ctx, doc, 16);
	fz_try(ctx)
	{
		for (int i = 0; i < fd->hmtx_len; i++)
		{
			int lo = fd->hmtx[i].lo, hi = fd->hmtx[i].hi;
			for (int c = lo; c <= hi; c++)
			{
				int end = c;
				if (want[c] >= 0)
					continue;
				while (end < hi && want[end + 1] < 0)
					end++;
				pdf_array_push_int(ctx, w, c);
				pdf_array_push_int(ctx, w, end);
				pdf_array_push_int(ctx, w, fd->hmtx[i].w);
				c = end;
			}
		}
		for (int c = 0; c < 65536; c++)
			if (want[c] >= 0)
			{
				pdf_obj *one;
				pdf_array_push_int(ctx, w, c);
				one = pdf_array_push_array(ctx, w, 1);
				pdf_array_push_int(ctx, one, want[c]);
			}
		pdf_dict_put(ctx, cidfont, PDF_NAME(W), w);
	}
	fz_always(ctx)
		pdf_drop_obj(ctx, w);
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* A non-symbolic TrueType font's encoding PDF/A wants: WinAnsi or MacRoman (as a name, or the base of a dictionary
 * whose differences name glyphs in the Adobe Glyph List). 0 fine, 1 put right where it can be without changing a
 * character shown (fixing), 2 not. Symbolic ones mustn't have one. */
static int pa_tt_encoding(fz_context *ctx, pa_found *f, pa_use *u)
{
	pdf_obj *font = u->font, *enc = pdf_dict_get(ctx, font, PDF_NAME(Encoding)), *base;
	int flags = pdf_to_int(ctx, pdf_dict_getp(ctx, font, "FontDescriptor/Flags")), safe = 1;
	if (flags & 4)
		return enc ? 2 : 0;
	base = pdf_is_dict(ctx, enc) ? pdf_dict_get(ctx, enc, PDF_NAME(BaseEncoding)) : enc;
	if (pdf_is_dict(ctx, enc))
	{
		pdf_obj *diff = pdf_dict_get(ctx, enc, PDF_NAME(Differences));
		for (int i = 0; i < pdf_array_len(ctx, diff); i++)
		{
			pdf_obj *item = pdf_array_get(ctx, diff, i);
			if (pdf_is_name(ctx, item) && !fz_unicode_from_glyph_name(pdf_to_name(ctx, item)))
				return 2;
		}
	}
	if (pdf_name_eq(ctx, base, PDF_NAME(WinAnsiEncoding)) || (pdf_is_name(ctx, base) && !strcmp(pdf_to_name(ctx, base), "MacRomanEncoding")))
		return 0;
	if (base)
		return 2;
	/* No base: codes go straight through the font's Unicode table, as WinAnsi takes them for every code but 0-31 and
	 * 127-159. */
	for (int c = 0; c < 256; c++)
		if (PA_BIT(u->any, c) && (c < 32 || (c >= 127 && c < 160)))
			safe = 0;
	if (!safe)
		return 2;
	if (f->fix)
	{
		if (pdf_is_dict(ctx, enc))
			pdf_dict_put(ctx, enc, PDF_NAME(BaseEncoding), PDF_NAME(WinAnsiEncoding));
		else
			pdf_dict_put(ctx, font, PDF_NAME(Encoding), PDF_NAME(WinAnsiEncoding));
	}
	return 1;
}

/* PDF/A-1: a Type 1 subset's CharSet must name each glyph text draws with it (it may name more). Fixing writes every
 * name the program has. */
static void pa_charset_drawn(fz_context *ctx, pa_found *f, pa_use *u, fz_font *prog)
{
	FT_Face face = fz_font_ft_face(ctx, prog);
	pdf_obj *desc = pdf_dict_get(ctx, u->font, PDF_NAME(FontDescriptor)), *cs = pdf_dict_gets(ctx, desc, "CharSet");
	const char *have = pdf_is_string(ctx, cs) ? pdf_to_str_buf(ctx, cs) : "";
	int ok = 1;
	if (!face || !pdf_is_dict(ctx, desc))
		return;
	for (int c = 0; c < 256 && ok; c++)
	{
		char name[64], key[70];
		int gid, err;
		size_t k;
		const char *at;
		if (!PA_BIT(u->seen, c) || (gid = pdf_font_cid_to_gid(ctx, u->fd, c)) <= 0)
			continue;
		fz_ft_lock(ctx);
		err = FT_Get_Glyph_Name(face, gid, name, sizeof name);
		fz_ft_unlock(ctx);
		if (err || !name[0])
			continue;
		fz_snprintf(key, sizeof key, "/%s", name);
		k = strlen(key);
		for (at = strstr(have, key); at && at[k] && at[k] != '/' && at[k] != ' '; at = strstr(at + 1, key))
			;
		ok = at != NULL;
	}
	if (ok)
		return;
	f->glyph_sets++;
	if (f->fix)
	{
		fz_buffer *all = fz_new_buffer(ctx, 256);
		fz_try(ctx)
		{
			for (int g = 0; g < face->num_glyphs; g++)
			{
				char name[64];
				int err;
				fz_ft_lock(ctx);
				err = FT_Get_Glyph_Name(face, g, name, sizeof name);
				fz_ft_unlock(ctx);
				if (!err && name[0] && strcmp(name, ".notdef"))
					fz_append_printf(ctx, all, "/%s", name);
			}
			pdf_dict_puts_drop(ctx, desc, "CharSet", pdf_new_string(ctx, (const char *)all->data, all->len));
		}
		fz_always(ctx)
			fz_drop_buffer(ctx, all);
		fz_catch(ctx)
			fz_rethrow(ctx);
	}
}

/* PDF/A-1: a CIDFont subset's CIDSet must list each CID text draws with it that the program has (veraPDF: "all
 * glyphs present in the embedded font subset and used for rendering"). Fixing adds the missing ones. */
static void pa_cidset_drawn(fz_context *ctx, pdf_document *doc, pa_found *f, pa_use *u)
{
	pdf_obj *cidfont = pdf_array_get(ctx, pdf_dict_get(ctx, u->font, PDF_NAME(DescendantFonts)), 0);
	pdf_obj *desc = pdf_dict_get(ctx, cidfont, PDF_NAME(FontDescriptor)), *set = pdf_dict_gets(ctx, desc, "CIDSet");
	fz_buffer *have = NULL, *bits = NULL;
	pdf_obj *sd = NULL, *ref = NULL;
	int top = -1, ok = 1;
	if (!pa_is_subset(ctx, cidfont) || !pdf_is_dict(ctx, desc))
		return;
	fz_var(have);
	fz_var(bits);
	fz_var(sd);
	fz_var(ref);
	fz_try(ctx)
	{
		if (pdf_is_stream(ctx, set))
			have = pdf_load_stream(ctx, set);
		for (int c = 0; c < 65536; c++)
		{
			if (!PA_BIT(u->any, c) || pdf_font_cid_to_gid(ctx, u->fd, c) <= 0)
				continue;
			top = c;
			if (!have || (size_t)(c >> 3) >= have->len || !(have->data[c >> 3] & (0x80 >> (c & 7))))
				ok = 0;
		}
		if (!ok)
		{
			f->glyph_sets++;
			if (f->fix)
			{
				size_t n = fz_maxz(have ? have->len : 0, (size_t)(top >> 3) + 1);
				bits = fz_new_buffer(ctx, n);
				if (have)
					fz_append_data(ctx, bits, have->data, have->len);
				while (bits->len < n)
					fz_append_byte(ctx, bits, 0);
				bits->data[0] |= 0x80; /* CID 0 */
				for (int c = 0; c <= top; c++)
					if (PA_BIT(u->any, c) && pdf_font_cid_to_gid(ctx, u->fd, c) > 0)
						bits->data[c >> 3] |= 0x80 >> (c & 7);
				sd = pdf_new_dict(ctx, doc, 1);
				ref = pdf_add_stream(ctx, doc, bits, sd, 0);
				pdf_dict_puts(ctx, desc, "CIDSet", ref);
			}
		}
	}
	fz_always(ctx)
	{
		pdf_drop_obj(ctx, ref);
		pdf_drop_obj(ctx, sd);
		fz_drop_buffer(ctx, bits);
		fz_drop_buffer(ctx, have);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* The fonts content used: widths that don't match the program (fixing: the program's put in), glyphs the program
 * hasn't got (left: PDF/A has no fix for them), TrueType encodings. */
static void pa_font_use(fz_context *ctx, pdf_document *doc, pa_found *f)
{
	int *want = NULL;
	fz_font *prog = NULL;
	fz_var(want);
	fz_var(prog);
	fz_try(ctx)
	{
		for (int i = 0; i < f->nuses; i++)
		{
			pa_use *u = &f->uses[i];
			pdf_obj *font = u->font, *widths = pdf_dict_get(ctx, font, PDF_NAME(Widths));
			int n = u->cid ? 65536 : 256, first = pdf_dict_get_int(ctx, font, PDF_NAME(FirstChar)), last = pdf_dict_get_int(ctx, font, PDF_NAME(LastChar));
			int bad = 0, missing = 0, lo = 255, hi = 0;
			/* Where the font's own Widths start (its entries are counted from there). A simple font has the codes 0
			 * to 255 and no others: a FirstChar below 0 or a LastChar above 255 (a damaged or made-up font) is kept
			 * to that range for everything that goes by code, or `want` (256 entries) is read past its end. */
			int ofirst = first;
			if (!u->cid)
			{
				first = fz_clampi(first, 0, 255);
				last = fz_clampi(last, 0, 255);
			}
			fz_free(ctx, want);
			want = NULL;
			want = fz_malloc_array(ctx, n, int);
			for (int c = 0; c < n; c++)
				want[c] = -1;
			if (u->t3w)
			{
				/* Type 3: widths from the glyph procedures (in glyph space, as Widths are). */
				float scale = pdf_array_get_real(ctx, pdf_dict_get(ctx, font, PDF_NAME(FontMatrix)), 0) * 1000;
				for (int c = 0; c < 256; c++)
				{
					if (!PA_BIT(u->any, c))
						continue;
					if (u->t3w[c] < 0)
					{
						missing = 1;
						continue;
					}
					if (PA_BIT(u->seen, c) && c >= first && c <= last && fabsf((pdf_array_get_real(ctx, widths, c - ofirst) - u->t3w[c]) * scale) > 1)
					{
						bad = 1;
						want[c] = (int)u->t3w[c];
					}
				}
				if (bad && f->fix)
				{
					/* Type 3 widths can be fractions: written as reals. */
					for (int c = first; c <= last; c++)
						if (want[c] >= 0)
							pdf_array_put_real(ctx, widths, c - ofirst, u->t3w[c]);
				}
			}
			else if (pa_font_embedded(ctx, font) && (prog = pa_program(ctx, font)) != NULL)
			{
				for (int c = 0; c < n; c++)
				{
					int gid, pw, dw;
					if (!PA_BIT(u->any, c))
						continue;
					gid = pdf_font_cid_to_gid(ctx, u->fd, c);
					if (gid <= 0)
					{
						/* .notdef, or a glyph the program hasn't got */
						missing = 1;
						continue;
					}
					if (!PA_BIT(u->seen, c))
						continue;
					pw = (int)floorf(fz_advance_glyph(ctx, prog, gid, 0) * 1000 + 0.5f);
					if (u->cid)
						dw = pdf_lookup_hmtx(ctx, u->fd, c).w;
					else if (widths && c >= first && c <= last)
						dw = pdf_array_get_int(ctx, widths, c - ofirst);
					else
						dw = -100000; /* no width given: PDF/A wants one */
					if (abs(pw - dw) > 1)
					{
						bad = 1;
						want[c] = pw;
						lo = fz_mini(lo, c), hi = fz_maxi(hi, c);
					}
				}
				if (bad && f->fix)
				{
					if (u->cid)
						pa_put_cid_widths(ctx, doc, pdf_array_get(ctx, pdf_dict_get(ctx, font, PDF_NAME(DescendantFonts)), 0), u->fd, want);
					else
						pa_put_widths(ctx, doc, font, widths ? fz_mini(first, lo) : lo, widths ? fz_maxi(last, hi) : hi, want);
				}
				if (f->part == 1 && !u->cid && pa_is_subset(ctx, font))
					pa_charset_drawn(ctx, f, u, prog);
				if (f->part == 1 && u->cid)
					pa_cidset_drawn(ctx, doc, f, u);
				fz_drop_font(ctx, prog);
				prog = NULL;
				if (pdf_name_eq(ctx, pdf_dict_get(ctx, font, PDF_NAME(Subtype)), PDF_NAME(TrueType)))
				{
					int enc = pa_tt_encoding(ctx, f, u);
					f->tt_encoding += enc == 1;
					f->tt_encoding_left += enc == 2;
				}
			}
			f->widths += bad;
			if (!f->fix && u->cid)
			{
				/* An embedded TrueType CIDFont that draws text needs its CID to glyph map. */
				pdf_obj *cidfont = pdf_array_get(ctx, pdf_dict_get(ctx, font, PDF_NAME(DescendantFonts)), 0), *map = pdf_dict_get(ctx, cidfont, PDF_NAME(CIDToGIDMap));
				int drawn = 0;
				for (int c = 0; c < 8192 && !drawn; c++)
					drawn = u->seen[c] != 0;
				if (drawn && pdf_name_eq(ctx, pdf_dict_get(ctx, cidfont, PDF_NAME(Subtype)), PDF_NAME(CIDFontType2)) &&
					pdf_dict_getp(ctx, cidfont, "FontDescriptor/FontFile2") && !pdf_is_stream(ctx, map) && !pdf_name_eq(ctx, map, PDF_NAME(Identity)))
					f->untyped_fonts++;
			}
			if (missing)
			{
				f->glyphs++;
				pa_add(ctx, &f->glyph_pages, u->page);
			}
		}
	}
	fz_always(ctx)
	{
		fz_drop_font(ctx, prog);
		fz_free(ctx, want);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* Content without resources of its own gets the ones it used (its caller's). */
static void pa_give_resources(fz_context *ctx, pa_found *f)
{
	for (int i = 0; i < pdf_array_len(ctx, f->inherits); i++)
	{
		pdf_obj *entry = pdf_array_get(ctx, f->inherits, i), *owner = pdf_array_get(ctx, entry, 0), *res = pdf_array_get(ctx, entry, 1);
		if (pdf_dict_get(ctx, owner, PDF_NAME(Resources)))
			continue;
		if (pdf_is_indirect(ctx, res))
			pdf_dict_put(ctx, owner, PDF_NAME(Resources), res);
		else
			pdf_dict_put_drop(ctx, owner, PDF_NAME(Resources), pdf_deep_copy_obj(ctx, res));
	}
}

/* ---- objects reachable from the catalog */

/* The actions PDF/A allows (part 1 before GoToE existed); everything else, set-state and no-op ones too, goes. */
static const char *pa_ok_actions[] = { "GoTo", "GoToR", "Thread", "URI", "SubmitForm", "GoToE", NULL };

/* 0 allowed, 1 JavaScript, 2 another action PDF/A forbids. */
static int pa_action(fz_context *ctx, pdf_obj *a, const char **name, int part)
{
	pdf_obj *s = pdf_dict_get(ctx, a, PDF_NAME(S));
	const char *n;
	if (!pdf_is_name(ctx, s))
		return 0;
	n = pdf_to_name(ctx, s);
	*name = n;
	if (!strcmp(n, "JavaScript"))
		return 1;
	if (!strcmp(n, "Named"))
	{
		const char *what = pdf_dict_get_name(ctx, a, PDF_NAME(N));
		*name = "a menu command";
		return strcmp(what, "NextPage") && strcmp(what, "PrevPage") && strcmp(what, "FirstPage") && strcmp(what, "LastPage") ? 2 : 0;
	}
	for (int i = 0; pa_ok_actions[i]; i++)
		if (!strcmp(n, pa_ok_actions[i]) && (part > 1 || strcmp(n, "GoToE")))
			return 0;
	return 2;
}

typedef struct
{
	pdf_document *doc;
	pa_found *f;
	char *seen;
	int len;
	int *stack;
	int top, cap;
	pdf_obj *fonts; /* set: only collect the fonts not in the file (no checks) */
} pa_walk;

static void pa_push(fz_context *ctx, pa_walk *w, pdf_obj *ref)
{
	int num = pdf_to_num(ctx, ref);
	if (num <= 0 || num >= w->len || w->seen[num])
		return;
	w->seen[num] = 1;
	if (w->top == w->cap)
	{
		int cap = w->cap ? w->cap * 2 : 256;
		w->stack = fz_realloc_array(ctx, w->stack, cap, int);
		w->cap = cap;
	}
	w->stack[w->top++] = num;
}

static int pa_has_filter(fz_context *ctx, pdf_obj *filter, const char *name)
{
	if (pdf_is_name(ctx, filter))
		return !strcmp(pdf_to_name(ctx, filter), name);
	for (int i = 0; i < pdf_array_len(ctx, filter); i++)
		if (!strcmp(pdf_to_name(ctx, pdf_array_get(ctx, filter, i)), name))
			return 1;
	return 0;
}

/* Only filters that decode to the stream's plain data (no picture formats). */
static int pa_plain_filters(fz_context *ctx, pdf_obj *filter)
{
	static const char *plain[] = { "LZWDecode", "LZW", "FlateDecode", "Fl", "ASCIIHexDecode", "AHx", "ASCII85Decode", "A85", "RunLengthDecode", "RL", NULL };
	int n = pdf_is_array(ctx, filter) ? pdf_array_len(ctx, filter) : 1;
	for (int i = 0; i < n; i++)
	{
		const char *f = pdf_to_name(ctx, pdf_is_array(ctx, filter) ? pdf_array_get(ctx, filter, i) : filter);
		int ok = 0;
		for (int k = 0; plain[k]; k++)
			ok |= !strcmp(f, plain[k]);
		if (!ok)
			return 0;
	}
	return 1;
}

/* JPEG 2000 data PDF/A-2 can't take (6.2.8.3): other than 1, 3 or 4 channels, differing or over 38 bit depths, and
 * (unless the picture names its colour space) colour specifications PDF/A doesn't allow. */
static int pa_jpx_bad(const unsigned char *d, size_t n, int has_cs)
{
	size_t pos = 0;
	if (n < 12 || memcmp(d + 4, "jP  ", 4))
		return 0; /* a bare codestream: no header to break the rules */
	while (pos + 8 <= n)
	{
		size_t len = ((size_t)d[pos] << 24) | (d[pos + 1] << 16) | (d[pos + 2] << 8) | d[pos + 3], head = 8;
		if (len == 1 && pos + 16 <= n)
		{
			len = ((size_t)d[pos + 12] << 24) | (d[pos + 13] << 16) | (d[pos + 14] << 8) | d[pos + 15];
			head = 16;
		}
		if (len == 0)
			len = n - pos;
		if (len < head || pos + len > n)
			return 0;
		if (!memcmp(d + pos + 4, "jp2h", 4))
		{
			size_t q = pos + head, end = pos + len;
			int colr = 0, approx1 = 0;
			while (q + 8 <= end)
			{
				size_t blen = ((size_t)d[q] << 24) | (d[q + 1] << 16) | (d[q + 2] << 8) | d[q + 3];
				const unsigned char *b = d + q + 8;
				if (blen < 8 || q + blen > end)
					break;
				if (!memcmp(d + q + 4, "ihdr", 4) && blen >= 22)
				{
					int nc = (b[8] << 8) | b[9], bpc = b[10];
					if ((nc != 1 && nc != 3 && nc != 4) || bpc == 255 || (bpc & 0x7f) + 1 > 38)
						return 1;
				}
				else if (!memcmp(d + q + 4, "bpcc", 4))
					return 1;
				else if (!memcmp(d + q + 4, "colr", 4) && blen >= 11 && !has_cs)
				{
					colr++;
					approx1 += b[2] == 1;
					if (b[0] < 1 || b[0] > 3 || (b[0] == 1 && blen >= 15 && ((b[3] << 24) | (b[4] << 16) | (b[5] << 8) | b[6]) == 19))
						return 1;
				}
				q += blen;
			}
			return colr > 1 && approx1 != 1;
		}
		pos += len;
	}
	return 0;
}

static pdf_obj *pa_icc(fz_context *ctx, pdf_document *doc, fz_colorspace *cs);

/* A picture (JPEG 2000, or 16-bit) stored again as plain 8-bit samples (compressed when saved), in the colour space it
 * decodes to. */
static void pa_unjpx(fz_context *ctx, pdf_document *doc, int num, pdf_obj *dict)
{
	fz_image *img = NULL;
	fz_pixmap *pix = NULL;
	fz_buffer *buf = NULL, *mask = NULL;
	pdf_obj *ref = pdf_new_indirect(ctx, doc, num, 0), *cs = NULL, *smask = NULL;
	fz_var(img);
	fz_var(pix);
	fz_var(buf);
	fz_var(mask);
	fz_var(cs);
	fz_var(smask);
	fz_try(ctx)
	{
		int w, h, n, alpha;
		img = pdf_load_image(ctx, doc, ref);
		pix = fz_get_pixmap_from_image(ctx, img, NULL, NULL, NULL, NULL);
		w = pix->w, h = pix->h, alpha = pix->alpha, n = pix->n - alpha;
		buf = fz_new_buffer(ctx, (size_t)w * h * n);
		if (alpha)
			mask = fz_new_buffer(ctx, (size_t)w * h);
		for (int y = 0; y < h; y++)
		{
			unsigned char *row = pix->samples + (size_t)y * pix->stride;
			for (int x = 0; x < w; x++)
			{
				fz_append_data(ctx, buf, row + (size_t)x * pix->n, n);
				if (alpha)
					fz_append_byte(ctx, mask, row[(size_t)x * pix->n + n]);
			}
		}
		/* The picture's own colour space stays where it names one (an indexed one's base: the samples come out as
		 * colours); otherwise what the data said. Decoding has applied any Decode array. */
		if (pdf_name_eq(ctx, pdf_array_get(ctx, pdf_dict_get(ctx, dict, PDF_NAME(ColorSpace)), 0), PDF_NAME(Indexed)))
		{
			pdf_obj *base = pdf_keep_obj(ctx, pdf_array_get(ctx, pdf_dict_get(ctx, dict, PDF_NAME(ColorSpace)), 1));
			pdf_dict_put_drop(ctx, dict, PDF_NAME(ColorSpace), base);
		}
		pdf_dict_del(ctx, dict, PDF_NAME(Decode));
		if (!pdf_dict_get(ctx, dict, PDF_NAME(ColorSpace)))
		{
			fz_colorspace *pcs = pix->colorspace;
			if (pcs && fz_colorspace_is_icc(ctx, pcs) && !fz_colorspace_is_device(ctx, pcs))
			{
				cs = pdf_new_array(ctx, doc, 2);
				pdf_array_push(ctx, cs, PDF_NAME(ICCBased));
				pdf_array_push_drop(ctx, cs, pa_icc(ctx, doc, pcs));
			}
			else
				cs = pdf_keep_obj(ctx, n == 1 ? PDF_NAME(DeviceGray) : n == 4 ? PDF_NAME(DeviceCMYK) : PDF_NAME(DeviceRGB));
			pdf_dict_put(ctx, dict, PDF_NAME(ColorSpace), cs);
		}
		if (mask && !pdf_dict_get(ctx, dict, PDF_NAME(SMask)) && pdf_dict_get_int(ctx, dict, PDF_NAME(SMaskInData)))
		{
			pdf_obj *md = pdf_new_dict(ctx, doc, 6);
			fz_try(ctx)
			{
				pdf_dict_put(ctx, md, PDF_NAME(Type), PDF_NAME(XObject));
				pdf_dict_put(ctx, md, PDF_NAME(Subtype), PDF_NAME(Image));
				pdf_dict_put_int(ctx, md, PDF_NAME(Width), w);
				pdf_dict_put_int(ctx, md, PDF_NAME(Height), h);
				pdf_dict_put(ctx, md, PDF_NAME(ColorSpace), PDF_NAME(DeviceGray));
				pdf_dict_put_int(ctx, md, PDF_NAME(BitsPerComponent), 8);
				smask = pdf_add_stream(ctx, doc, mask, md, 0);
			}
			fz_always(ctx)
				pdf_drop_obj(ctx, md);
			fz_catch(ctx)
				fz_rethrow(ctx);
			pdf_dict_put(ctx, dict, PDF_NAME(SMask), smask);
		}
		pdf_dict_del(ctx, dict, PDF_NAME(SMaskInData));
		pdf_dict_del(ctx, dict, PDF_NAME(DecodeParms));
		pdf_dict_put_int(ctx, dict, PDF_NAME(Width), w);
		pdf_dict_put_int(ctx, dict, PDF_NAME(Height), h);
		pdf_dict_put_int(ctx, dict, PDF_NAME(BitsPerComponent), 8);
		pdf_update_stream(ctx, doc, ref, buf, 0);
	}
	fz_always(ctx)
	{
		pdf_drop_obj(ctx, smask);
		pdf_drop_obj(ctx, cs);
		fz_drop_buffer(ctx, mask);
		fz_drop_buffer(ctx, buf);
		fz_drop_pixmap(ctx, pix);
		fz_drop_image(ctx, img);
		pdf_drop_obj(ctx, ref);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

static void pa_stream(fz_context *ctx, pa_walk *w, int num, pdf_obj *dict)
{
	pa_found *f = w->f;
	pdf_obj *filter = pdf_dict_get(ctx, dict, PDF_NAME(Filter));
	if (pa_has_filter(ctx, filter, "JPXDecode") && pdf_name_eq(ctx, pdf_dict_get(ctx, dict, PDF_NAME(Subtype)), PDF_NAME(Image)))
	{
		/* PDF/A-1 has no JPEG 2000 at all. */
		int bad = f->part == 1;
		if (!bad)
		{
			fz_buffer *raw = pdf_load_raw_stream_number(ctx, w->doc, num);
			fz_try(ctx)
				bad = pa_jpx_bad(raw->data, raw->len, pdf_dict_get(ctx, dict, PDF_NAME(ColorSpace)) != NULL);
			fz_always(ctx)
				fz_drop_buffer(ctx, raw);
			fz_catch(ctx)
				fz_rethrow(ctx);
		}
		if (bad)
		{
			f->jpx++;
			if (f->fix)
				pa_unjpx(ctx, w->doc, num, dict);
		}
	}
	else if (f->part == 1 && pdf_name_eq(ctx, pdf_dict_get(ctx, dict, PDF_NAME(Subtype)), PDF_NAME(Image)) &&
		!pdf_dict_get_bool(ctx, dict, PDF_NAME(ImageMask)) && pdf_dict_get_int(ctx, dict, PDF_NAME(BitsPerComponent)) > 8)
	{
		f->deep++;
		if (f->fix)
			pa_unjpx(ctx, w->doc, num, dict);
	}
	if (pa_has_filter(ctx, filter, "LZWDecode") || pa_has_filter(ctx, filter, "LZW"))
	{
		f->lzw++;
		if (w->f->fix && pa_plain_filters(ctx, filter))
		{
			/* Stored plain; saving compresses it again with Flate. */
			fz_buffer *buf = pdf_load_stream_number(ctx, w->doc, num);
			pdf_obj *ref = pdf_new_indirect(ctx, w->doc, num, 0);
			fz_try(ctx)
				pdf_update_stream(ctx, w->doc, ref, buf, 0);
			fz_always(ctx)
			{
				pdf_drop_obj(ctx, ref);
				fz_drop_buffer(ctx, buf);
			}
			fz_catch(ctx)
				fz_rethrow(ctx);
		}
		else if (w->f->fix)
			f->lzw_left++;
	}
	if (pdf_dict_get(ctx, dict, PDF_NAME(F)) || pdf_dict_gets(ctx, dict, "FFilter") || pdf_dict_gets(ctx, dict, "FDecodeParms"))
	{
		f->external++;
		if (f->fix)
		{
			pdf_dict_del(ctx, dict, PDF_NAME(F));
			pdf_dict_dels(ctx, dict, "FFilter");
			pdf_dict_dels(ctx, dict, "FDecodeParms");
		}
	}
	if (pdf_name_eq(ctx, pdf_dict_get(ctx, dict, PDF_NAME(Subtype)), PDF_NAME(PS)))
	{
		if (f->fix)
			f->postscript++;
		else
			pdf_array_push_drop(ctx, f->ps_streams, pdf_new_indirect(ctx, w->doc, num, 0));
		if (f->fix)
		{
			/* PostScript only printers ran: an empty form in its place. */
			fz_buffer *empty = fz_new_buffer(ctx, 1);
			pdf_obj *ref = pdf_new_indirect(ctx, w->doc, num, 0);
			fz_try(ctx)
			{
				pdf_dict_put(ctx, dict, PDF_NAME(Subtype), PDF_NAME(Form));
				pdf_dict_put_rect(ctx, dict, PDF_NAME(BBox), fz_make_rect(0, 0, 0, 0));
				pdf_update_stream(ctx, w->doc, ref, empty, 0);
			}
			fz_always(ctx)
			{
				pdf_drop_obj(ctx, ref);
				fz_drop_buffer(ctx, empty);
			}
			fz_catch(ctx)
				fz_rethrow(ctx);
		}
	}
}

static int pa_is_font(fz_context *ctx, pdf_obj *obj);

static int pa_intent_ok(const char *n)
{
	return !strcmp(n, "RelativeColorimetric") || !strcmp(n, "AbsoluteColorimetric") || !strcmp(n, "Perceptual") || !strcmp(n, "Saturation");
}

static int pa_blend_ok(fz_context *ctx, pdf_obj *bm)
{
	static const char *modes[] = { "Normal", "Compatible", "Multiply", "Screen", "Overlay", "Darken", "Lighten", "ColorDodge", "ColorBurn",
		"HardLight", "SoftLight", "Difference", "Exclusion", "Hue", "Saturation", "Color", "Luminosity", NULL };
	int n = pdf_is_array(ctx, bm) ? pdf_array_len(ctx, bm) : 1;
	for (int i = 0; i < n; i++)
	{
		pdf_obj *m = pdf_is_array(ctx, bm) ? pdf_array_get(ctx, bm, i) : bm;
		int ok = 0;
		for (int k = 0; modes[k] && !ok; k++)
			ok = pdf_is_name(ctx, m) && !strcmp(pdf_to_name(ctx, m), modes[k]);
		if (!ok)
			return 0;
	}
	return 1;
}

/* A halftone's transfer function: primaries (and the default) must have none, other colorants one. */
static void pa_halftone_tf(fz_context *ctx, pa_found *f, pdf_obj *ht, const char *colorant)
{
	int primary = !colorant || !strcmp(colorant, "Default") || !strcmp(colorant, "Cyan") || !strcmp(colorant, "Magenta") ||
		!strcmp(colorant, "Yellow") || !strcmp(colorant, "Black");
	pdf_obj *tf = pdf_dict_gets(ctx, ht, "TransferFunction");
	if (primary && tf)
	{
		f->gstate++;
		if (f->fix)
			pdf_dict_dels(ctx, ht, "TransferFunction");
	}
	else if (!primary && !tf)
	{
		f->gstate++;
		if (f->fix)
			pdf_dict_puts_drop(ctx, ht, "TransferFunction", pdf_new_name(ctx, "Identity"));
	}
}

/* Graphics settings PDF/A doesn't allow, put right where a value can be. */
static void pa_gstate(fz_context *ctx, pa_found *f, pdf_obj *d, pdf_obj *sub)
{
	pdf_obj *ri = pdf_dict_get(ctx, d, PDF_NAME(RI)), *bm = pdf_dict_get(ctx, d, PDF_NAME(BM)), *ht = pdf_dict_gets(ctx, d, "HT");
	pdf_obj *intent = pdf_name_eq(ctx, sub, PDF_NAME(Image)) ? pdf_dict_get(ctx, d, PDF_NAME(Intent)) : NULL;
	if (ri && !pa_intent_ok(pdf_to_name(ctx, ri)))
	{
		f->gstate++;
		if (f->fix)
			pdf_dict_put(ctx, d, PDF_NAME(RI), PDF_NAME(RelativeColorimetric));
	}
	if (intent && !pa_intent_ok(pdf_to_name(ctx, intent)))
	{
		f->gstate++;
		if (f->fix)
			pdf_dict_put(ctx, d, PDF_NAME(Intent), PDF_NAME(RelativeColorimetric));
	}
	if (bm && !pa_blend_ok(ctx, bm))
	{
		f->gstate++;
		if (f->fix)
			pdf_dict_put(ctx, d, PDF_NAME(BM), PDF_NAME(Normal));
	}
	if (f->part == 1)
	{
		/* PDF/A-1 has no transparency: see-through objects can't be taken out without changing the page. */
		pdf_obj *sm = pdf_dict_get(ctx, d, PDF_NAME(SMask)), *ca = pdf_dict_get(ctx, d, PDF_NAME(CA)), *ca2 = pdf_dict_get(ctx, d, PDF_NAME(ca));
		if (bm && pa_blend_ok(ctx, bm) && !pdf_name_eq(ctx, bm, PDF_NAME(Normal)) && !(pdf_is_name(ctx, bm) && !strcmp(pdf_to_name(ctx, bm), "Compatible")))
			f->transparency++;
		if (sm && !pdf_name_eq(ctx, sm, PDF_NAME(None)))
			f->transparency++;
		if ((ca && fabsf(pdf_to_real(ctx, ca) - 1) > 0.000001f) || (ca2 && fabsf(pdf_to_real(ctx, ca2) - 1) > 0.000001f))
			f->transparency++;
		return; /* halftones and overprinting are PDF/A-2's rules */
	}
	if (pdf_dict_gets(ctx, d, "HTP"))
	{
		f->gstate++;
		if (f->fix)
			pdf_dict_dels(ctx, d, "HTP");
	}
	if (pdf_is_dict(ctx, ht))
	{
		int type = pdf_to_int(ctx, pdf_dict_gets(ctx, ht, "HalftoneType"));
		if (type != 1 && type != 5)
		{
			/* Threshold halftones: the device's own instead. */
			f->gstate++;
			if (f->fix)
				pdf_dict_dels(ctx, d, "HT");
		}
		else if (type == 1)
			pa_halftone_tf(ctx, f, ht, NULL);
		else
			for (int i = 0; i < pdf_dict_len(ctx, ht); i++)
			{
				pdf_obj *one = pdf_dict_get_val(ctx, ht, i);
				if (pdf_is_dict(ctx, one) && pdf_dict_gets(ctx, one, "HalftoneType"))
					pa_halftone_tf(ctx, f, one, pdf_to_name(ctx, pdf_dict_get_key(ctx, ht, i)));
			}
	}
	if (pdf_dict_gets(ctx, d, "HalftoneType") && pdf_dict_gets(ctx, d, "HalftoneName"))
	{
		f->gstate++;
		if (f->fix)
			pdf_dict_dels(ctx, d, "HalftoneName");
	}
	/* Overprint mode 1 means nothing for ICC-based CMYK, which device CMYK becomes without a CMYK output intent. */
	if (pdf_dict_get_int(ctx, d, PDF_NAME(OPM)) == 1 && f->oi != 4 && (pdf_dict_get_bool(ctx, d, PDF_NAME(OP)) || pdf_dict_get_bool(ctx, d, PDF_NAME(op))))
	{
		f->opm++;
		if (f->fix)
			pdf_dict_put_int(ctx, d, PDF_NAME(OPM), 0);
	}
}

/* The character collection of a predefined CMap (ISO 32000-1 Table 118), or NULL. */
static const char *pa_cmap_ordering(const char *name)
{
	static const char *map[][2] = {
		{ "UniGB", "GB1" }, { "GB", "GB1" }, { "UniCNS", "CNS1" }, { "B5", "CNS1" }, { "HKscs", "CNS1" }, { "ETen", "CNS1" }, { "CNS", "CNS1" },
		{ "UniJIS", "Japan1" }, { "83pv", "Japan1" }, { "90m", "Japan1" }, { "90p", "Japan1" }, { "Add-", "Japan1" }, { "EUC-", "Japan1" },
		{ "Ext-", "Japan1" }, { "UniKS", "Korea1" }, { "KSC", "Korea1" },
	};
	if (!strcmp(name, "H") || !strcmp(name, "V"))
		return "Japan1";
	for (size_t i = 0; i < nelem(map); i++)
		if (!strncmp(name, map[i][0], strlen(map[i][0])))
			return map[i][1];
	return NULL;
}

/* A Type 0 font: its CIDFont's character collection must be its CMap's (Identity CMaps take any); an embedded TrueType
 * CIDFont needs its CID to glyph map. Both are details readers go by the font for. */
static void pa_type0(fz_context *ctx, pa_found *f, pdf_obj *font)
{
	pdf_obj *enc = pdf_dict_get(ctx, font, PDF_NAME(Encoding)), *cidfont = pdf_array_get(ctx, pdf_dict_get(ctx, font, PDF_NAME(DescendantFonts)), 0);
	pdf_obj *have = pdf_dict_get(ctx, cidfont, PDF_NAME(CIDSystemInfo)), *want = NULL, *map = pdf_dict_get(ctx, cidfont, PDF_NAME(CIDToGIDMap));
	const char *ordering = NULL;
	if (!pdf_is_dict(ctx, cidfont))
		return;
	/* (The check counts this where the font draws text: pa_font_use.) */
	if (f->fix && pdf_name_eq(ctx, pdf_dict_get(ctx, cidfont, PDF_NAME(Subtype)), PDF_NAME(CIDFontType2)) && pdf_dict_getp(ctx, cidfont, "FontDescriptor/FontFile2") &&
		!pdf_is_stream(ctx, map) && !pdf_name_eq(ctx, map, PDF_NAME(Identity)))
	{
		f->untyped_fonts++;
		pdf_dict_put(ctx, cidfont, PDF_NAME(CIDToGIDMap), PDF_NAME(Identity));
	}
	if (pdf_is_array(ctx, have))
		have = pdf_array_get(ctx, have, 0);
	if (pdf_is_stream(ctx, enc))
	{
		want = pdf_dict_get(ctx, enc, PDF_NAME(CIDSystemInfo));
		if (pdf_is_array(ctx, want))
			want = pdf_array_get(ctx, want, 0);
	}
	else if (pdf_is_name(ctx, enc) && !pdf_name_eq(ctx, enc, PDF_NAME(Identity_H)) && !pdf_name_eq(ctx, enc, PDF_NAME(Identity_V)))
		ordering = pa_cmap_ordering(pdf_to_name(ctx, enc));
	if (!pdf_is_dict(ctx, have) || (!pdf_is_dict(ctx, want) && !ordering))
		return;
	if (want ? strcmp(pdf_dict_get_text_string(ctx, have, PDF_NAME(Registry)), pdf_dict_get_text_string(ctx, want, PDF_NAME(Registry))) ||
			strcmp(pdf_dict_get_text_string(ctx, have, PDF_NAME(Ordering)), pdf_dict_get_text_string(ctx, want, PDF_NAME(Ordering))) ||
			pdf_dict_get_int(ctx, have, PDF_NAME(Supplement)) > pdf_dict_get_int(ctx, want, PDF_NAME(Supplement))
		: strcmp(pdf_dict_get_text_string(ctx, have, PDF_NAME(Registry)), "Adobe") || strcmp(pdf_dict_get_text_string(ctx, have, PDF_NAME(Ordering)), ordering))
	{
		f->untyped_fonts++;
		if (f->fix)
		{
			pdf_obj *csi = pdf_dict_put_dict(ctx, cidfont, PDF_NAME(CIDSystemInfo), 3);
			pdf_dict_put_text_string(ctx, csi, PDF_NAME(Registry), want ? pdf_dict_get_text_string(ctx, want, PDF_NAME(Registry)) : "Adobe");
			pdf_dict_put_text_string(ctx, csi, PDF_NAME(Ordering), want ? pdf_dict_get_text_string(ctx, want, PDF_NAME(Ordering)) : ordering);
			pdf_dict_put_int(ctx, csi, PDF_NAME(Supplement), want ? pdf_dict_get_int(ctx, want, PDF_NAME(Supplement)) : 0);
		}
	}
}

static void pa_dict(fz_context *ctx, pa_walk *w, pdf_obj *d)
{
	pa_found *f = w->f;
	pdf_obj *sub = pdf_dict_get(ctx, d, PDF_NAME(Subtype)), *tr2;
	static const char *keys[] = { "A", "OpenAction", "Next", NULL };
	/* XMP on pages, pictures and forms is held to PDF/A's rules like the document's. It may use the document's
	 * extension schemas, but not when fixing: the document's XMP is written again without them. */
	if (d != pdf_resolve_indirect(ctx, pdf_dict_get(ctx, pdf_trailer(ctx, w->doc), PDF_NAME(Root))) &&
		pa_xmp_foreign(ctx, pdf_dict_get(ctx, d, PDF_NAME(Metadata)), f->part, f->fix ? NULL : f->xmp, f->fix))
	{
		f->object_meta++;
		if (f->fix)
			pdf_dict_del(ctx, d, PDF_NAME(Metadata));
	}
	/* Font dictionaries must say they are fonts (some producers leave it out; readers cope). */
	if (!pdf_dict_get(ctx, d, PDF_NAME(Type)) && pa_is_font(ctx, d))
	{
		f->untyped_fonts++;
		if (f->fix)
			pdf_dict_put(ctx, d, PDF_NAME(Type), PDF_NAME(Font));
	}
	if (pdf_dict_get(ctx, d, PDF_NAME(AF)))
	{
		pdf_obj *af = pdf_dict_get(ctx, d, PDF_NAME(AF));
		for (int i = 0; i < (pdf_is_array(ctx, af) ? pdf_array_len(ctx, af) : 1); i++)
			pdf_array_push(ctx, f->afs, pdf_is_array(ctx, af) ? pdf_array_get(ctx, af, i) : af);
	}
	pa_gstate(ctx, f, d, sub);
	if (pdf_name_eq(ctx, sub, PDF_NAME(Type0)))
		pa_type0(ctx, f, d);
	/* A signature a copy can't keep valid (its bytes change): its value goes, with the field left unsigned. */
	if (f->fix == 1 && pdf_dict_get(ctx, d, PDF_NAME(V)) && pdf_name_eq(ctx, pdf_dict_get_inheritable(ctx, d, PDF_NAME(FT)), PDF_NAME(Sig)))
	{
		f->signatures++;
		pdf_dict_del(ctx, d, PDF_NAME(V));
	}
	/* Form fields can't have actions of their own. */
	if (pdf_name_eq(ctx, sub, PDF_NAME(Widget)) && pdf_dict_get(ctx, d, PDF_NAME(A)))
	{
		f->actions++;
		pa_note_action(f, "form field actions");
		if (f->fix)
			pdf_dict_del(ctx, d, PDF_NAME(A));
	}
	/* A subset's glyph list must be exact, and often isn't. PDF/A-2 makes it optional (it goes when fixing); PDF/A-1
	 * wants one (it's written from the font). */
	if (f->part >= 2 && f->fix && pdf_name_eq(ctx, pdf_dict_get(ctx, d, PDF_NAME(Type)), PDF_NAME(FontDescriptor)) &&
		(pdf_dict_gets(ctx, d, "CIDSet") || pdf_dict_gets(ctx, d, "CharSet")))
	{
		f->glyph_lists++;
		pdf_dict_dels(ctx, d, "CIDSet");
		pdf_dict_dels(ctx, d, "CharSet");
	}
	if (f->part == 1 && pa_is_subset(ctx, d))
		pa_glyph_set(ctx, w->doc, f, d);
	if (f->part == 1)
	{
		/* No embedded files at all, wherever a file specification holds one. */
		if (pdf_dict_get(ctx, d, PDF_NAME(EF)))
		{
			f->attachments++;
			if (f->fix)
				pdf_dict_del(ctx, d, PDF_NAME(EF));
		}
		/* Transparency groups: harmless to take off when nothing on the page is see-through. */
		if (pdf_name_eq(ctx, pdf_dict_getp(ctx, d, "Group/S"), PDF_NAME(Transparency)))
		{
			f->groups++;
			if (f->fix)
				pdf_dict_del(ctx, d, PDF_NAME(Group));
		}
		if ((pdf_name_eq(ctx, sub, PDF_NAME(Image)) || pdf_name_eq(ctx, sub, PDF_NAME(Form))) && pdf_dict_get(ctx, d, PDF_NAME(SMask)))
			f->transparency++;
		if (pdf_dict_get(ctx, d, PDF_NAME(Rect)) && pdf_dict_get(ctx, d, PDF_NAME(CA)) && fabsf(pdf_dict_get_real(ctx, d, PDF_NAME(CA)) - 1) > 0.000001f)
			f->transparency++;
		/* Pictures of 1, 2, 4 or 8 bits (masks 1). */
		if (pdf_name_eq(ctx, sub, PDF_NAME(Image)) && pdf_dict_get_bool(ctx, d, PDF_NAME(ImageMask)) && pdf_dict_get(ctx, d, PDF_NAME(BitsPerComponent)) &&
			pdf_dict_get_int(ctx, d, PDF_NAME(BitsPerComponent)) != 1)
		{
			f->deep++;
			if (f->fix)
				pdf_dict_put_int(ctx, d, PDF_NAME(BitsPerComponent), 1);
		}
	}
	for (int k = 0; keys[k]; k++)
	{
		pdf_obj *a = pdf_dict_gets(ctx, d, keys[k]);
		int n = pdf_is_array(ctx, a) ? pdf_array_len(ctx, a) : 1, bad = 0;
		for (int i = 0; i < n; i++)
		{
			const char *name = NULL;
			int kind = pa_action(ctx, pdf_is_array(ctx, a) ? pdf_array_get(ctx, a, i) : a, &name, f->part);
			if (kind == 1)
				f->scripts++;
			else if (kind == 2)
			{
				f->actions++;
				pa_note_action(f, name);
			}
			bad |= kind;
		}
		if (bad && f->fix)
			pdf_dict_dels(ctx, d, keys[k]);
	}
	if (pdf_dict_get(ctx, d, PDF_NAME(AA)))
	{
		f->actions++;
		pa_note_action(f, "automatic actions");
		if (f->fix)
			pdf_dict_del(ctx, d, PDF_NAME(AA));
	}
	if (pdf_name_eq(ctx, sub, PDF_NAME(Image)))
	{
		if (pdf_dict_gets(ctx, d, "Alternates") || pdf_dict_gets(ctx, d, "OPI") || pdf_dict_get_bool(ctx, d, PDF_NAME(Interpolate)))
		{
			f->images++;
			if (f->fix)
			{
				pdf_dict_dels(ctx, d, "Alternates");
				pdf_dict_dels(ctx, d, "OPI");
				pdf_dict_del(ctx, d, PDF_NAME(Interpolate));
			}
		}
	}
	else if (pdf_name_eq(ctx, sub, PDF_NAME(Form)))
	{
		if (pdf_dict_gets(ctx, d, "Ref") || pdf_dict_gets(ctx, d, "OPI"))
		{
			f->reference++;
			if (f->fix)
			{
				pdf_dict_dels(ctx, d, "Ref");
				pdf_dict_dels(ctx, d, "OPI");
			}
		}
		if (pdf_is_indirect(ctx, pdf_dict_get(ctx, d, PDF_NAME(PS))))
			pdf_array_push(ctx, f->ps_alts, pdf_dict_get(ctx, d, PDF_NAME(PS)));
		/* Counted where content uses the form (pa_op_Do_form); fixing takes it out wherever it is. */
		if (f->fix && (pdf_dict_gets(ctx, d, "Subtype2") || pdf_dict_get(ctx, d, PDF_NAME(PS))))
		{
			f->postscript++;
			pdf_dict_dels(ctx, d, "Subtype2");
			pdf_dict_del(ctx, d, PDF_NAME(PS));
		}
	}
	if (pdf_dict_get(ctx, d, PDF_NAME(TR)))
	{
		f->transfer++;
		if (f->fix)
			pdf_dict_del(ctx, d, PDF_NAME(TR));
	}
	tr2 = pdf_dict_get(ctx, d, PDF_NAME(TR2));
	if (tr2 && !pdf_name_eq(ctx, tr2, PDF_NAME(Default)))
	{
		f->transfer++;
		if (f->fix)
			pdf_dict_put(ctx, d, PDF_NAME(TR2), PDF_NAME(Default));
	}
}

/* ISO 19005-1 6.1.12, -2 6.1.13: integers, strings and names no bigger than PDF/A readers must handle. */
static void pa_limits(fz_context *ctx, pa_found *f, pdf_obj *v)
{
	if (pdf_is_int(ctx, v))
	{
		int64_t i = pdf_to_int64(ctx, v);
		f->limits += i > 2147483647 || i < -2147483647 - 1;
	}
	else if (pdf_is_string(ctx, v))
		f->limits += pdf_to_str_len(ctx, v) > (f->part == 1 ? 65535u : 32767u);
	else if (pdf_is_name(ctx, v))
		f->limits += strlen(pdf_to_name(ctx, v)) > 127;
	else if (pdf_is_real(ctx, v) && f->part == 1)
		f->limits += fabsf(pdf_to_real(ctx, v)) > 32767;
	else if (pdf_is_array(ctx, v))
		f->limits += (f->part == 1 && pdf_array_len(ctx, v) > 8191) ||
			(pdf_name_eq(ctx, pdf_array_get(ctx, v, 0), PDF_NAME(DeviceN)) && pdf_array_len(ctx, pdf_array_get(ctx, v, 1)) > (f->part == 1 ? 8 : 32));
	else if (pdf_is_dict(ctx, v) && f->part == 1)
		f->limits += pdf_dict_len(ctx, v) > 4095;
}

/* An ICC profile PDF/A takes in a colour space: for input, output, a monitor or colour conversion, of grey, RGB,
 * CMYK or Lab as its N says; version below 5 (PDF/A-1: below 3). */
static int pa_icc_ok(fz_context *ctx, pdf_obj *p, int part)
{
	fz_buffer *buf = NULL;
	int ok = 0;
	if (!pdf_is_stream(ctx, p))
		return 0;
	fz_var(buf);
	fz_try(ctx)
	{
		buf = pdf_load_stream(ctx, p);
		if (buf->len >= 128)
		{
			const unsigned char *d = buf->data;
			int n = pdf_dict_get_int(ctx, p, PDF_NAME(N));
			int cs = !memcmp(d + 16, "GRAY", 4) ? 1 : !memcmp(d + 16, "RGB ", 4) || !memcmp(d + 16, "Lab ", 4) ? 3 : !memcmp(d + 16, "CMYK", 4) ? 4 : 0;
			ok = (!memcmp(d + 12, "prtr", 4) || !memcmp(d + 12, "mntr", 4) || !memcmp(d + 12, "scnr", 4) || !memcmp(d + 12, "spac", 4)) &&
				cs && cs == n && d[8] < (part == 1 ? 3 : 5);
		}
	}
	fz_always(ctx)
		fz_drop_buffer(ctx, buf);
	fz_catch(ctx)
	{
		fz_rethrow_if(ctx, FZ_ERROR_TRYLATER);
		fz_ignore_error(ctx);
		ok = 0;
	}
	return ok;
}

static pdf_obj *pa_icc(fz_context *ctx, pdf_document *doc, fz_colorspace *cs);

static void pa_visit(fz_context *ctx, pa_walk *w, pdf_obj *obj, int depth)
{
	if (depth > 64)
		return;
	if (pdf_is_indirect(ctx, obj))
	{
		pa_push(ctx, w, obj);
		return;
	}
	if (pdf_is_array(ctx, obj))
	{
		/* An ICC-based colour space whose profile PDF/A can't take: a standard one for its components instead (one
		 * for the document, however many spaces name the old). Each profile is read once. */
		if (!w->fonts && pdf_name_eq(ctx, pdf_array_get(ctx, obj, 0), PDF_NAME(ICCBased)))
		{
			pa_found *f = w->f;
			pdf_obj *prof = pdf_array_get(ctx, obj, 1);
			int ok;
			if (pdf_array_contains(ctx, f->icc_good, prof))
				ok = 1;
			else if (pdf_array_contains(ctx, f->icc_bad, prof))
				ok = 0;
			else
			{
				ok = pa_icc_ok(ctx, prof, f->part);
				if (pdf_is_indirect(ctx, prof))
					pdf_array_push(ctx, ok ? f->icc_good : f->icc_bad, prof);
			}
			if (!ok)
			{
				int n = pdf_dict_get_int(ctx, prof, PDF_NAME(N));
				f->icc++;
				if (f->fix && (n == 1 || n == 3 || n == 4))
				{
					if (!f->icc_std[n])
						f->icc_std[n] = pa_icc(ctx, w->doc, n == 1 ? fz_device_gray(ctx) : n == 3 ? fz_device_rgb(ctx) : fz_device_cmyk(ctx));
					pdf_array_put(ctx, obj, 1, f->icc_std[n]);
				}
			}
		}
		for (int i = 0; i < pdf_array_len(ctx, obj); i++)
		{
			if (!w->fonts)
				pa_limits(ctx, w->f, pdf_array_get(ctx, obj, i));
			pa_visit(ctx, w, pdf_array_get(ctx, obj, i), depth + 1);
		}
	}
	else if (pdf_is_dict(ctx, obj))
	{
		if (!w->fonts)
		{
			pa_dict(ctx, w, obj);
			pa_limits(ctx, w->f, obj);
		}
		for (int i = 0; i < pdf_dict_len(ctx, obj); i++)
		{
			if (!w->fonts)
			{
				pa_limits(ctx, w->f, pdf_dict_get_key(ctx, obj, i));
				pa_limits(ctx, w->f, pdf_dict_get_val(ctx, obj, i));
			}
			pa_visit(ctx, w, pdf_dict_get_val(ctx, obj, i), depth + 1);
		}
	}
}

/* A font dictionary: typed as one, or (some producers leave the type out) a font subtype with a font name.
 * CIDFonts come with the Type0 font that uses them. */
static int pa_is_font(fz_context *ctx, pdf_obj *obj)
{
	pdf_obj *type = pdf_dict_get(ctx, obj, PDF_NAME(Type)), *sub = pdf_dict_get(ctx, obj, PDF_NAME(Subtype));
	if (pdf_name_eq(ctx, sub, PDF_NAME(CIDFontType0)) || pdf_name_eq(ctx, sub, PDF_NAME(CIDFontType2)))
		return 0;
	if (pdf_name_eq(ctx, type, PDF_NAME(Font)))
		return 1;
	return !type && pdf_dict_get(ctx, obj, PDF_NAME(BaseFont)) &&
		(pdf_name_eq(ctx, sub, PDF_NAME(Type1)) || pdf_name_eq(ctx, sub, PDF_NAME(MMType1)) || pdf_name_eq(ctx, sub, PDF_NAME(TrueType)) ||
			pdf_name_eq(ctx, sub, PDF_NAME(Type0)));
}

/* Every object a reader can reach from the catalog (the trailer's Encrypt and Info aren't content). With `fonts`:
 * only collects into it the fonts not in the file. */
static void pa_objects(fz_context *ctx, pdf_document *doc, pa_found *f, pdf_obj *fonts)
{
	pa_walk w = { doc, f, NULL, pdf_xref_len(ctx, doc), NULL, 0, 0, fonts };
	fz_var(w.stack);
	w.seen = fz_calloc(ctx, w.len > 0 ? w.len : 1, 1);
	fz_try(ctx)
	{
		pa_visit(ctx, &w, pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Root)), 0);
		while (w.top)
		{
			int num = w.stack[--w.top];
			pdf_obj *obj = NULL;
			fz_var(obj);
			fz_try(ctx)
			{
				obj = pdf_load_object(ctx, doc, num);
				if (fonts)
				{
					if (pa_is_font(ctx, obj) && !pa_font_embedded(ctx, obj))
						pdf_array_push_drop(ctx, fonts, pdf_new_indirect(ctx, doc, num, 0));
				}
				else if (pdf_obj_num_is_stream(ctx, doc, num))
					pa_stream(ctx, &w, num, obj);
				pa_visit(ctx, &w, obj, 0);
			}
			fz_always(ctx)
				pdf_drop_obj(ctx, obj);
			fz_catch(ctx)
			{
				fz_rethrow_if(ctx, FZ_ERROR_TRYLATER);
				fz_ignore_error(ctx);
			}
		}
	}
	fz_always(ctx)
	{
		fz_free(ctx, w.seen);
		fz_free(ctx, w.stack);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* ---- catalog, attachments, annotations */

/* An output intent's profile as PDF/A takes it: for output or a monitor, grey, RGB or CMYK as its N says, ICC
 * version below 5 (PDF/A-1: below 3). Its components, or 0. */
static int pa_profile_ok(fz_context *ctx, pdf_obj *p, int part)
{
	fz_buffer *buf = NULL;
	int n = 0;
	fz_var(buf);
	fz_try(ctx)
	{
		buf = pdf_load_stream(ctx, p);
		if (buf->len >= 128)
		{
			const unsigned char *d = buf->data;
			int cs = !memcmp(d + 16, "GRAY", 4) ? 1 : !memcmp(d + 16, "RGB ", 4) ? 3 : !memcmp(d + 16, "CMYK", 4) ? 4 : 0;
			if ((!memcmp(d + 12, "prtr", 4) || !memcmp(d + 12, "mntr", 4)) && cs && cs == pdf_dict_get_int(ctx, p, PDF_NAME(N)) && d[8] < (part == 1 ? 3 : 5))
				n = cs;
		}
	}
	fz_always(ctx)
		fz_drop_buffer(ctx, buf);
	fz_catch(ctx)
	{
		fz_rethrow_if(ctx, FZ_ERROR_TRYLATER);
		fz_ignore_error(ctx);
		n = 0;
	}
	return n;
}

static int pa_output_intent(fz_context *ctx, pdf_document *doc, int *bad, int part)
{
	pdf_obj *list = pdf_dict_getp(ctx, pdf_trailer(ctx, doc), "Root/OutputIntents"), *profile = NULL;
	int n = 0;
	*bad = 0;
	for (int i = 0; i < pdf_array_len(ctx, list); i++)
	{
		pdf_obj *oi = pdf_array_get(ctx, list, i), *p = pdf_dict_get(ctx, oi, PDF_NAME(DestOutputProfile));
		int k;
		if (strcmp(pdf_dict_get_name(ctx, oi, PDF_NAME(S)), "GTS_PDFA1"))
		{
			/* Others (PDF/X) must share the profile, and not point to one elsewhere. */
			if ((p && profile && pdf_resolve_indirect(ctx, p) != pdf_resolve_indirect(ctx, profile)) || pdf_dict_gets(ctx, oi, "DestOutputProfileRef"))
				*bad = 1;
			continue;
		}
		if (!pdf_is_stream(ctx, p) || (profile && pdf_resolve_indirect(ctx, p) != pdf_resolve_indirect(ctx, profile)) || !(k = pa_profile_ok(ctx, p, part)))
		{
			*bad = 1;
			continue;
		}
		profile = p;
		n = k;
	}
	/* A PDF/X intent listed first, with another profile than the PDF/A one. */
	for (int i = 0; profile && i < pdf_array_len(ctx, list); i++)
	{
		pdf_obj *p = pdf_dict_get(ctx, pdf_array_get(ctx, list, i), PDF_NAME(DestOutputProfile));
		if (p && pdf_resolve_indirect(ctx, p) != pdf_resolve_indirect(ctx, profile))
			*bad = 1;
	}
	return *bad ? 0 : n;
}

static char *pa_xmp(fz_context *ctx, pdf_document *doc);
static void pa_xmp_value(const char *xmp, const char *prop, char *out, size_t size);

/* An attached file that is itself PDF/A-1 or -2: what part 2 allows attached. */
static int pa_file_is_pdfa(fz_context *ctx, pdf_obj *fs)
{
	pdf_obj *ef = pdf_dict_getp(ctx, fs, "EF/F");
	fz_buffer *buf = NULL;
	fz_stream *stm = NULL;
	pdf_document *sub = NULL;
	char *xmp = NULL;
	int ok = 0;
	if (!ef)
		ef = pdf_dict_getp(ctx, fs, "EF/UF");
	if (!pdf_is_stream(ctx, ef))
		return 0;
	fz_var(buf);
	fz_var(stm);
	fz_var(sub);
	fz_var(xmp);
	fz_try(ctx)
	{
		buf = pdf_load_stream(ctx, ef);
		if (buf->len > 5 && !memcmp(buf->data, "%PDF-", 5))
		{
			char part[16];
			stm = fz_open_buffer(ctx, buf);
			sub = pdf_open_document_with_stream(ctx, stm);
			xmp = pa_xmp(ctx, sub);
			pa_xmp_value(xmp ? xmp : "", "pdfaid:part", part, sizeof part);
			ok = part[0] == '1' || part[0] == '2';
		}
	}
	fz_always(ctx)
	{
		fz_free(ctx, xmp);
		pdf_drop_document(ctx, sub);
		fz_drop_stream(ctx, stm);
		fz_drop_buffer(ctx, buf);
	}
	fz_catch(ctx)
	{
		/* Damaged, or locked with a password: not one part 2 can keep. */
		fz_rethrow_if(ctx, FZ_ERROR_TRYLATER);
		fz_ignore_error(ctx);
		ok = 0;
	}
	return ok;
}

static const char *pa_mime(const char *name)
{
	static const char *types[][2] = {
		{ ".pdf", "application/pdf" }, { ".xml", "text/xml" }, { ".txt", "text/plain" }, { ".csv", "text/csv" },
		{ ".json", "application/json" }, { ".htm", "text/html" }, { ".html", "text/html" }, { ".png", "image/png" },
		{ ".jpg", "image/jpeg" }, { ".jpeg", "image/jpeg" }, { ".gif", "image/gif" }, { ".tif", "image/tiff" },
		{ ".tiff", "image/tiff" }, { ".zip", "application/zip" },
		{ ".docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document" },
		{ ".xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet" },
		{ ".pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation" },
	};
	size_t n = strlen(name);
	for (size_t i = 0; i < nelem(types); i++)
	{
		size_t k = strlen(types[i][0]);
		if (n > k && !fz_strcasecmp(name + n - k, types[i][0]))
			return types[i][1];
	}
	return "application/octet-stream";
}

/* Part 3: what an attached file needs (its relationship, Unicode name, type and date). 1 when something's missing
 * (and, fixing, put in). */
static int pa_file_complete(fz_context *ctx, pa_found *f, pdf_obj *fs, const char *now)
{
	pdf_obj *ef = pdf_dict_getp(ctx, fs, "EF/F");
	int missing = 0;
	if (!ef)
		ef = pdf_dict_getp(ctx, fs, "EF/UF");
	if (!pdf_dict_gets(ctx, fs, "AFRelationship"))
	{
		missing = 1;
		if (f->fix)
			pdf_dict_puts_drop(ctx, fs, "AFRelationship", pdf_new_name(ctx, "Unspecified"));
	}
	if (!pdf_dict_get(ctx, fs, PDF_NAME(UF)))
	{
		missing = 1;
		if (f->fix)
			pdf_dict_put_text_string(ctx, fs, PDF_NAME(UF), pdf_dict_get_text_string(ctx, fs, PDF_NAME(F)));
	}
	if (ef && !pdf_dict_get(ctx, ef, PDF_NAME(Subtype)))
	{
		missing = 1;
		if (f->fix)
			pdf_dict_put_name(ctx, ef, PDF_NAME(Subtype), pa_mime(pdf_dict_get_text_string(ctx, fs, PDF_NAME(UF))));
	}
	if (ef && !pdf_dict_getp(ctx, ef, "Params/ModDate"))
	{
		missing = 1;
		if (f->fix && now)
		{
			pdf_obj *params = pdf_dict_get(ctx, ef, PDF_NAME(Params));
			if (!pdf_is_dict(ctx, params))
				params = pdf_dict_put_dict(ctx, ef, PDF_NAME(Params), 2);
			pdf_dict_put_string(ctx, params, PDF_NAME(ModDate), now, strlen(now));
		}
	}
	return missing;
}

static int pa_associated(fz_context *ctx, pa_found *f, pdf_obj *fs)
{
	for (int i = 0; i < pdf_array_len(ctx, f->afs); i++)
		if (pdf_resolve_indirect(ctx, pdf_array_get(ctx, f->afs, i)) == pdf_resolve_indirect(ctx, fs))
			return 1;
	return 0;
}

static void pa_af_add(fz_context *ctx, pdf_document *doc, pdf_obj *owner, pdf_obj *fs)
{
	pdf_obj *af = pdf_dict_get(ctx, owner, PDF_NAME(AF));
	if (!pdf_is_array(ctx, af))
		af = pdf_dict_put_array(ctx, owner, PDF_NAME(AF), 1);
	for (int i = 0; i < pdf_array_len(ctx, af); i++)
		if (pdf_resolve_indirect(ctx, pdf_array_get(ctx, af, i)) == pdf_resolve_indirect(ctx, fs))
			return;
	(void)doc;
	pdf_array_push(ctx, af, fs);
}

/* The document's attached files: part 2 allows PDF files only, part 3 any file described as part 3 asks. */
static void pa_files(fz_context *ctx, pdf_document *doc, pa_found *f, const char *pdf_now)
{
	pdf_obj *root = pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Root));
	pdf_obj *tree = pdf_load_name_tree(ctx, doc, PDF_NAME(EmbeddedFiles)), *keep = NULL;
	fz_var(keep);
	fz_try(ctx)
	{
		int n = pdf_dict_len(ctx, tree), removed = 0;
		keep = pdf_new_dict(ctx, doc, n > 0 ? n : 1);
		for (int i = 0; i < n; i++)
		{
			pdf_obj *fs = pdf_dict_get_val(ctx, tree, i);
			if (f->part == 1 || (f->part == 2 && !pa_file_is_pdfa(ctx, fs)))
			{
				f->attachments++;
				removed++;
				continue;
			}
			pdf_dict_put(ctx, keep, pdf_dict_get_key(ctx, tree, i), fs);
			if (f->part == 3)
			{
				f->attachments += pa_file_complete(ctx, f, fs, pdf_now);
				/* Associated with something (the document, when nothing else). */
				if (!pa_associated(ctx, f, fs))
				{
					if (f->fix)
						pa_af_add(ctx, doc, root, fs);
					else
						f->attachments++;
				}
			}
		}
		if (removed && f->fix)
			write_embedded_files(ctx, doc, keep);
	}
	fz_always(ctx)
	{
		pdf_drop_obj(ctx, keep);
		pdf_drop_obj(ctx, tree);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

static int pa_bad_annot_type(fz_context *ctx, pdf_obj *st, int part)
{
	static const char *bad[] = { "3D", "Sound", "Screen", "Movie", "RichMedia", NULL };
	for (int i = 0; bad[i]; i++)
		if (!strcmp(pdf_to_name(ctx, st), bad[i]))
			return 1;
	return part == 1 && pdf_name_eq(ctx, st, PDF_NAME(FileAttachment));
}

/* PDF/A-1 knows PDF 1.4's kinds of annotation; others with a look of their own can stay as stamps (same look). */
static int pa_annot_kind_14(fz_context *ctx, pdf_obj *st)
{
	static const char *ok[] = { "Text", "Link", "FreeText", "Line", "Square", "Circle", "Highlight", "Underline", "Squiggly", "StrikeOut", "Stamp",
		"Ink", "Popup", "Widget", "PrinterMark", "TrapNet", NULL };
	for (int i = 0; ok[i]; i++)
		if (!strcmp(pdf_to_name(ctx, st), ok[i]))
			return 1;
	return 0;
}

static int pa_is_button(fz_context *ctx, pdf_obj *a);

/* A look of several states where PDF/A wants one stream (all but buttons): the one showing. */
static pdf_obj *pa_states_look(fz_context *ctx, pdf_obj *a)
{
	pdf_obj *n = pdf_dict_getp(ctx, a, "AP/N"), *as = pdf_dict_get(ctx, a, PDF_NAME(AS)), *pick;
	if (!pdf_is_dict(ctx, n) || pdf_is_stream(ctx, n) || pa_is_button(ctx, a))
		return NULL;
	pick = as ? pdf_dict_get(ctx, n, as) : NULL;
	if (!pdf_is_stream(ctx, pick))
		pick = pdf_dict_len(ctx, n) ? pdf_dict_get_val(ctx, n, 0) : NULL;
	return pdf_is_stream(ctx, pick) ? pick : NULL;
}

#define PA_NOT_SHOWN (PDF_ANNOT_IS_INVISIBLE | PDF_ANNOT_IS_HIDDEN | PDF_ANNOT_IS_NO_VIEW | PDF_ANNOT_IS_TOGGLE_NO_VIEW)

static int pa_zero_rect(fz_context *ctx, pdf_obj *annot)
{
	fz_rect r = pdf_dict_get_rect(ctx, annot, PDF_NAME(Rect));
	return r.x1 - r.x0 == 0 || r.y1 - r.y0 == 0;
}

static int pa_is_button(fz_context *ctx, pdf_obj *a)
{
	return pdf_name_eq(ctx, pdf_dict_get(ctx, a, PDF_NAME(Subtype)), PDF_NAME(Widget)) && pdf_name_eq(ctx, pdf_dict_get_inheritable(ctx, a, PDF_NAME(FT)), PDF_NAME(Btn));
}

/* A button whose normal look is one stream, where PDF/A wants it under a state's name. */
static int pa_button_stream(fz_context *ctx, pdf_obj *a)
{
	return pa_is_button(ctx, a) && pdf_is_stream(ctx, pdf_dict_getp(ctx, a, "AP/N"));
}

/* A button's single look put under its state's name (as it shows now: its AS, or Off). */
static void pa_button_states(fz_context *ctx, pdf_obj *a)
{
	pdf_obj *ap = pdf_dict_get(ctx, a, PDF_NAME(AP)), *stm = pdf_keep_obj(ctx, pdf_dict_get(ctx, ap, PDF_NAME(N)));
	const char *as = pdf_dict_get_name(ctx, a, PDF_NAME(AS));
	char state[64];
	fz_strlcpy(state, *as ? as : "Off", sizeof state);
	fz_try(ctx)
	{
		pdf_obj *n = pdf_dict_put_dict(ctx, ap, PDF_NAME(N), 1);
		pdf_dict_puts(ctx, n, state, stm);
		pdf_dict_put_name(ctx, a, PDF_NAME(AS), state);
	}
	fz_always(ctx)
		pdf_drop_obj(ctx, stm);
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* An empty look for an annotation MuPDF can't draw: PDF/A wants one, and it had none to show. */
static void pa_blank_look(fz_context *ctx, pdf_document *doc, pdf_obj *a)
{
	fz_rect r = pdf_dict_get_rect(ctx, a, PDF_NAME(Rect));
	pdf_obj *dict = pdf_new_dict(ctx, doc, 4), *stm = NULL, *ap;
	fz_buffer *empty = fz_new_buffer(ctx, 1);
	fz_var(stm);
	fz_try(ctx)
	{
		pdf_dict_put(ctx, dict, PDF_NAME(Type), PDF_NAME(XObject));
		pdf_dict_put(ctx, dict, PDF_NAME(Subtype), PDF_NAME(Form));
		pdf_dict_put_rect(ctx, dict, PDF_NAME(BBox), fz_make_rect(0, 0, r.x1 - r.x0, r.y1 - r.y0));
		stm = pdf_add_stream(ctx, doc, empty, dict, 0);
		ap = pdf_dict_get(ctx, a, PDF_NAME(AP));
		if (!pdf_is_dict(ctx, ap))
			ap = pdf_dict_put_dict(ctx, a, PDF_NAME(AP), 1);
		pdf_dict_put(ctx, ap, PDF_NAME(N), stm);
		if (pa_is_button(ctx, a))
			pa_button_states(ctx, a);
	}
	fz_always(ctx)
	{
		pdf_drop_obj(ctx, stm);
		pdf_drop_obj(ctx, dict);
		fz_drop_buffer(ctx, empty);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* Annotations, checked from their objects (fixing works on the loaded page instead). */
static void pa_annots(fz_context *ctx, pdf_document *doc, pa_found *f)
{
	int pages = pdf_count_pages(ctx, doc);
	for (int i = 0; i < pages; i++)
	{
		pdf_obj *annots = pdf_dict_get(ctx, pdf_lookup_page_obj(ctx, doc, i), PDF_NAME(Annots));
		for (int k = 0; k < pdf_array_len(ctx, annots); k++)
		{
			pdf_obj *a = pdf_array_get(ctx, annots, k), *st = pdf_dict_get(ctx, a, PDF_NAME(Subtype)), *ap;
			int flags = pdf_dict_get_int(ctx, a, PDF_NAME(F));
			if (!pdf_is_dict(ctx, a))
				continue;
			if (pa_bad_annot_type(ctx, st, f->part) || (f->part == 1 && !pa_annot_kind_14(ctx, st) && !pdf_dict_getp(ctx, a, "AP/N")))
			{
				pa_add(ctx, &f->annot_types, i);
				continue;
			}
			if (f->part == 1 && !pa_annot_kind_14(ctx, st))
				f->annot_kinds++;
			if (f->part == 1 && (f->oi == 1 || f->oi == 4) && (pdf_dict_get(ctx, a, PDF_NAME(C)) || pdf_dict_get(ctx, a, PDF_NAME(IC))))
				f->annot_colours++;
			if (pdf_name_eq(ctx, st, PDF_NAME(Popup)))
				continue;
			if (pdf_name_eq(ctx, st, PDF_NAME(FileAttachment)))
			{
				pdf_obj *fs = pdf_dict_get(ctx, a, PDF_NAME(FS));
				if (f->part == 2 && !pa_file_is_pdfa(ctx, fs))
					f->attachments++;
				else if (f->part == 3)
					f->attachments += pa_file_complete(ctx, f, fs, NULL) || !pa_associated(ctx, f, fs);
			}
			if (!(flags & PDF_ANNOT_IS_PRINT) || (flags & PA_NOT_SHOWN))
				pa_add(ctx, &f->annot_flags, i);
			ap = pdf_dict_get(ctx, a, PDF_NAME(AP));
			if (pdf_dict_get(ctx, ap, PDF_NAME(D)) || pdf_dict_get(ctx, ap, PDF_NAME(R)))
				pa_add(ctx, &f->annot_ap, i);
			else if (pa_button_stream(ctx, a) || pa_states_look(ctx, a))
				pa_add(ctx, &f->annot_ap, i);
			else if (!pdf_name_eq(ctx, st, PDF_NAME(Link)) && !pa_zero_rect(ctx, a) && !pdf_dict_get(ctx, ap, PDF_NAME(N)))
				pa_add(ctx, &f->annot_ap, i);
		}
	}
}

static void pa_catalog(fz_context *ctx, pdf_document *doc, pa_found *f)
{
	pdf_obj *trailer = pdf_trailer(ctx, doc), *root = pdf_dict_get(ctx, trailer, PDF_NAME(Root));
	pdf_obj *names = pdf_dict_get(ctx, root, PDF_NAME(Names)), *form = pdf_dict_get(ctx, root, PDF_NAME(AcroForm));
	pdf_obj *oc = pdf_dict_get(ctx, root, PDF_NAME(OCProperties)), *configs;
	f->encrypted = pdf_dict_get(ctx, trailer, PDF_NAME(Encrypt)) != NULL;
	f->version = f->part > 1 && doc->version > 17;
	if (f->part == 1)
	{
		/* PDF/A-1 is PDF 1.4: no layers (taking them off shows every layer), at most 8 388 607 objects. */
		if (f->fix)
			doc->version = 14;
		f->limits += pdf_xref_len(ctx, doc) > 8388607;
		if (oc)
		{
			f->ocg = 1;
			if (f->fix)
				pdf_dict_del(ctx, root, PDF_NAME(OCProperties));
			oc = NULL;
		}
	}
	if (pdf_dict_get(ctx, names, PDF_NAME(JavaScript)))
	{
		f->scripts++;
		if (f->fix)
			pdf_dict_del(ctx, names, PDF_NAME(JavaScript));
	}
	f->xfa = pdf_dict_get(ctx, form, PDF_NAME(XFA)) != NULL;
	f->need_ap = pdf_dict_get_bool(ctx, form, PDF_NAME(NeedAppearances));
	if (f->fix)
	{
		pa_del(ctx, form, PDF_NAME(XFA));
		if (f->version)
			doc->version = 17;
	}
	/* Layers: every configuration named, none switching layers by itself. */
	configs = pdf_dict_get(ctx, oc, PDF_NAME(Configs));
	for (int i = -1; oc && i < pdf_array_len(ctx, configs); i++)
	{
		pdf_obj *c = i < 0 ? pdf_dict_get(ctx, oc, PDF_NAME(D)) : pdf_array_get(ctx, configs, i);
		if (!pdf_is_dict(ctx, c))
			continue;
		if (!pdf_dict_get(ctx, c, PDF_NAME(Name)) || pdf_dict_get(ctx, c, PDF_NAME(AS)))
		{
			f->layers++;
			if (f->fix)
			{
				if (!pdf_dict_get(ctx, c, PDF_NAME(Name)))
					pdf_dict_put_text_string(ctx, c, PDF_NAME(Name), i < 0 ? "Default" : "Layers");
				pdf_dict_del(ctx, c, PDF_NAME(AS));
			}
		}
	}
	f->oi = pa_output_intent(ctx, doc, &f->bad_oi, f->part);
	/* Rendering XFA isn't PDF/A's: a catalog asking for it is treated as XFA. */
	if (pdf_dict_gets(ctx, root, "NeedsRendering"))
	{
		f->xfa = 1;
		if (f->fix)
			pdf_dict_dels(ctx, root, "NeedsRendering");
	}
	/* Permissions set by signatures (which a copy can't keep valid). */
	if (f->fix == 1 && pdf_dict_get(ctx, root, PDF_NAME(Perms)))
		pdf_dict_del(ctx, root, PDF_NAME(Perms));
}

/* ---- metadata */

static char *pa_xmp(fz_context *ctx, pdf_document *doc)
{
	pdf_obj *md = pdf_dict_getp(ctx, pdf_trailer(ctx, doc), "Root/Metadata");
	fz_buffer *buf;
	char *s = NULL;
	if (!pdf_is_stream(ctx, md))
		return NULL;
	buf = pdf_load_stream(ctx, md);
	fz_try(ctx)
		s = pa_xmp_decode(ctx, buf);
	fz_always(ctx)
		fz_drop_buffer(ctx, buf);
	fz_catch(ctx)
		fz_rethrow(ctx);
	return s;
}

/* An XMP property's simple value (as an attribute or an element), or "". */
static void pa_xmp_value(const char *xmp, const char *prop, char *out, size_t size)
{
	const char *p = xmp;
	out[0] = 0;
	while (p && (p = strstr(p, prop)) != NULL)
	{
		const char *q = p + strlen(prop);
		size_t n = 0;
		while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')
			q++;
		if (*q == '=')
		{
			char quote;
			q++;
			while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')
				q++;
			quote = *q++;
			while (*q && *q != quote && n + 1 < size)
				out[n++] = *q++;
		}
		else if (*q == '>')
		{
			q++;
			while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')
				q++;
			while (*q && *q != '<' && n + 1 < size)
				out[n++] = *q++;
			while (n && (out[n - 1] == ' ' || out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == '\t'))
				n--;
		}
		else
		{
			p = q;
			continue;
		}
		out[n] = 0;
		return;
	}
}

static void pa_xml_escape(fz_context *ctx, fz_buffer *b, const char *s)
{
	for (; s && *s; s++)
	{
		unsigned char ch = (unsigned char)*s;
		if (ch == '&')
			fz_append_string(ctx, b, "&amp;");
		else if (ch == '<')
			fz_append_string(ctx, b, "&lt;");
		else if (ch == '>')
			fz_append_string(ctx, b, "&gt;");
		else if (ch == '"')
			fz_append_string(ctx, b, "&quot;");
		else if (ch >= 0x20 || ch == '\t' || ch == '\n')
			fz_append_byte(ctx, b, ch);
	}
}

/* A PDF date read in full: v = year, month, day, hour, minute, second (missing ones as PDF says: 1 or 0); tz the zone
 * as XMP writes it ("Z", "+05:30"), "Z" when none is given. 0 when it isn't a PDF date. */
static int pa_pdf_date(const char *s, int v[6], char tz[8])
{
	static const int width[6] = { 4, 2, 2, 2, 2, 2 }, dflt[6] = { 0, 1, 1, 0, 0, 0 };
	if (!strncmp(s, "D:", 2))
		s += 2;
	for (int k = 0; k < 6; k++)
	{
		v[k] = dflt[k];
		if (!PA_DIGIT(*s))
		{
			if (k == 0)
				return 0;
			continue;
		}
		v[k] = 0;
		for (int i = 0; i < width[k]; i++, s++)
		{
			if (!PA_DIGIT(*s))
				return 0;
			v[k] = v[k] * 10 + (*s - '0');
		}
	}
	if (v[1] < 1 || v[1] > 12 || v[2] < 1 || v[2] > 31 || v[3] > 23 || v[4] > 59 || v[5] > 59)
		return 0;
	if (!*s || *s == 'Z' || *s == 'z')
	{
		fz_strlcpy(tz, "Z", 8);
		return !*s || !s[1] || (s[1] == '0' && s[2] == '0');
	}
	if ((*s == '+' || *s == '-') && PA_DIGIT(s[1]) && PA_DIGIT(s[2]))
	{
		const char *m = s + 3;
		if (*m == '\'')
			m++;
		fz_snprintf(tz, 8, "%c%.2s:%.2s", *s, s + 1, PA_DIGIT(m[0]) && PA_DIGIT(m[1]) ? m : "00");
		return 1;
	}
	return 0;
}

/* A PDF date ("D:20240131120000+05'30'") as XMP writes it ("2024-01-31T12:00:00+05:30"), as far as it goes. */
static void pa_iso_date(const char *pdf, char *out, size_t size)
{
	char d[15] = { 0 };
	const char *tz;
	size_t n = 0;
	out[0] = 0;
	if (!strncmp(pdf, "D:", 2))
		pdf += 2;
	while (n < 14 && pdf[n] >= '0' && pdf[n] <= '9')
		n++;
	if (n < 4)
		return;
	memcpy(d, pdf, n);
	tz = pdf + n;
	if (n >= 12)
		fz_snprintf(out, size, "%.4s-%.2s-%.2sT%.2s:%.2s:%.2s", d, n >= 6 ? d + 4 : "01", n >= 8 ? d + 6 : "01", d + 8, d + 10, n >= 14 ? d + 12 : "00");
	else if (n >= 8)
		fz_snprintf(out, size, "%.4s-%.2s-%.2s", d, d + 4, d + 6);
	else
		fz_snprintf(out, size, "%.4s", d);
	if (n >= 12 && (*tz == 'Z' || *tz == 'z'))
		fz_strlcat(out, "Z", size);
	else if (n >= 12 && (*tz == '+' || *tz == '-') && PA_DIGIT(tz[1]) && PA_DIGIT(tz[2]))
	{
		char zone[8];
		const char *m = tz + 3;
		if (*m == '\'')
			m++;
		fz_snprintf(zone, sizeof zone, "%c%.2s:%.2s", *tz, tz + 1, PA_DIGIT(m[0]) && PA_DIGIT(m[1]) ? m : "00");
		fz_strlcat(out, zone, size);
	}
}

static const char *pa_info_keys[][2] = {
	{ "Title", "dc:title" }, { "Author", "dc:creator" }, { "Subject", "dc:description" }, { "Keywords", "pdf:Keywords" },
	{ "Creator", "xmp:CreatorTool" }, { "Producer", "pdf:Producer" }, { "CreationDate", "xmp:CreateDate" }, { "ModDate", "xmp:ModifyDate" },
};

/* The document information entries the XMP doesn't repeat ("Title, Author"), into `out`. */
static void pa_info_mismatch(fz_context *ctx, pdf_document *doc, const char *xmp, char *out, size_t size)
{
	pdf_obj *info = pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Info));
	out[0] = 0;
	for (size_t i = 0; i < nelem(pa_info_keys); i++)
	{
		pdf_obj *o = pdf_dict_gets(ctx, info, pa_info_keys[i][0]);
		const char *v = pdf_to_text_string(ctx, o);
		int ok = 0, dv[6];
		char tz[8];
		if (o && !pdf_is_string(ctx, o))
			v = "?"; /* not text: nothing in the XMP can match it */
		if (!o)
			continue;
		if (!*v)
			ok = strstr(xmp, pa_info_keys[i][1]) != NULL; /* empty, but there: the XMP must have it too */
		else if (i >= 6 && !pa_pdf_date(v, dv, tz))
			ok = 0;
		else if (i >= 6)
		{
			char iso[40], have[64];
			fz_snprintf(iso, sizeof iso, "%04d-%02d-%02dT%02d:%02d:%02d", dv[0], dv[1], dv[2], dv[3], dv[4], dv[5]);
			pa_xmp_value(xmp, pa_info_keys[i][1], have, sizeof have);
			/* Same moment to the second (zones written either way). */
			ok = iso[0] && !strncmp(have, iso, strlen(iso) < 19 ? strlen(iso) : 19);
		}
		else
		{
			fz_buffer *b = fz_new_buffer(ctx, 64);
			char *esc = NULL;
			fz_try(ctx)
			{
				pa_xml_escape(ctx, b, v);
				esc = buffer_to_string(ctx, b);
				ok = strstr(xmp, pa_info_keys[i][1]) && strstr(xmp, esc);
			}
			fz_always(ctx)
			{
				fz_free(ctx, esc);
				fz_drop_buffer(ctx, b);
			}
			fz_catch(ctx)
				fz_rethrow(ctx);
		}
		if (!ok && strlen(out) + strlen(pa_info_keys[i][0]) + 3 < size)
		{
			if (out[0])
				fz_strlcat(out, ", ", size);
			fz_strlcat(out, pa_info_keys[i][0], size);
		}
	}
}

static void pa_json_pages(fz_context *ctx, fz_buffer *b, const char *key, pa_list *l)
{
	fz_append_printf(ctx, b, ",\"%s\":[", key);
	for (int i = 0; i < l->n; i++)
		fz_append_printf(ctx, b, "%s%d", i ? "," : "", l->v[i]);
	fz_append_byte(ctx, b, ']');
}

static void pa_init(fz_context *ctx, pdf_document *doc, pa_found *f, int part, int fix)
{
	memset(f, 0, sizeof *f);
	f->part = part;
	f->fix = fix;
	f->fonts = pdf_new_array(ctx, doc, 4);
	f->owners = pdf_new_array(ctx, doc, 4);
	f->inherits = pdf_new_array(ctx, doc, 4);
	f->afs = pdf_new_array(ctx, doc, 4);
	f->ps_streams = pdf_new_array(ctx, doc, 1);
	f->ps_alts = pdf_new_array(ctx, doc, 1);
	f->icc_good = pdf_new_array(ctx, doc, 1);
	f->icc_bad = pdf_new_array(ctx, doc, 1);
	f->xmp = pa_xmp(ctx, doc);
}

static int pa_font_bold(fz_context *ctx, pdf_obj *desc, const char *name)
{
	return pdf_to_int(ctx, pdf_dict_gets(ctx, desc, "FontWeight")) >= 600 || (pdf_dict_get_int(ctx, desc, PDF_NAME(Flags)) & (1 << 18)) ||
		strstr(name, "Bold") || strstr(name, "bold") || strstr(name, "Black") || strstr(name, "Heavy");
}

/* [...]: fonts not in the file, with what's needed to pick one to put in (engine/pdfa.rs FontNeed). */
static void pa_json_fonts(fz_context *ctx, fz_buffer *b, pdf_obj *fonts)
{
	fz_append_byte(ctx, b, '[');
	for (int i = 0; i < pdf_array_len(ctx, fonts); i++)
	{
		pdf_obj *font = pdf_array_get(ctx, fonts, i), *desc = font;
		pdf_obj *sub = pdf_dict_get(ctx, font, PDF_NAME(Subtype));
		const char *name = pdf_dict_get_name(ctx, font, PDF_NAME(BaseFont)), *plus = strchr(name, '+');
		const char *clean;
		int simple = !pdf_name_eq(ctx, sub, PDF_NAME(Type0)), flags, len = 0;
		if (plus && plus - name == 6)
			name = plus + 1;
		if (!simple)
			desc = pdf_array_get(ctx, pdf_dict_get(ctx, font, PDF_NAME(DescendantFonts)), 0);
		desc = pdf_dict_get(ctx, desc, PDF_NAME(FontDescriptor));
		flags = pdf_dict_get_int(ctx, desc, PDF_NAME(Flags));
		clean = pdf_clean_font_name(name);
		fz_append_printf(ctx, b, "%s{\"num\":%d,\"name\":", i ? "," : "", pdf_to_num(ctx, font));
		json_str(ctx, b, name);
		fz_append_string(ctx, b, ",\"base14\":");
		json_str(ctx, b, fz_lookup_base14_font(ctx, clean, &len) ? clean : "");
		fz_append_string(ctx, b, ",\"type\":");
		json_str(ctx, b, pdf_to_name(ctx, sub));
		fz_append_printf(ctx, b, ",\"simple\":%s,\"bold\":%s,\"italic\":%s,\"serif\":%s,\"symbolic\":%s}", simple ? "true" : "false",
			pa_font_bold(ctx, desc, name) ? "true" : "false",
			(flags & 64) || pdf_dict_get_real(ctx, desc, PDF_NAME(ItalicAngle)) != 0 || strstr(name, "Italic") || strstr(name, "Oblique") ? "true" : "false",
			(flags & 2) ? "true" : "false", (flags & 4) ? "true" : "false");
	}
	fz_append_byte(ctx, b, ']');
}

/* The fonts not in the file that the catalog reaches (no page content read): what Save as PDF/A embeds first. A font
 * in resources no content uses may come along; the content scan after fixing finds any left. JSON {"fonts":[...]}. */
char *fo_pdfa_fonts(fo_ctx *c, fo_doc *d)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	pdf_obj *fonts = NULL;
	fz_buffer *b = NULL;
	char *s = NULL;
	pa_found f;
	if (!pdf)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return NULL;
	}
	memset(&f, 0, sizeof f);
	fz_var(fonts);
	fz_var(b);
	fz_try(CTX)
	{
		fonts = pdf_new_array(CTX, pdf, 8);
		pa_objects(CTX, pdf, &f, fonts);
		b = fz_new_buffer(CTX, 256);
		fz_append_string(CTX, b, "{\"fonts\":");
		pa_json_fonts(CTX, b, fonts);
		fz_append_byte(CTX, b, '}');
		s = buffer_to_string(CTX, b);
	}
	fz_always(CTX)
	{
		pdf_drop_obj(CTX, fonts);
		fz_drop_buffer(CTX, b);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

/* Checks the document against PDF/A-`part` (1, 2 or 3) level b. JSON: what's claimed and what was found (see
 * engine/pdfa.rs). */
char *fo_pdfa_check(fo_ctx *c, fo_doc *d, int part)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	fz_buffer *b = NULL;
	char *s = NULL;
	pa_found f;
	if (!pdf)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return NULL;
	}
	memset(&f, 0, sizeof f);
	fz_var(b);
	fz_try(CTX)
	{
		char pa_part[16], conformance[16], mismatch[128], problem[200] = "";
		const char *xmp;
		pa_init(CTX, pdf, &f, part, 0);
		pa_catalog(CTX, pdf, &f);
		pa_objects(CTX, pdf, &f, NULL);
		pa_files(CTX, pdf, &f, NULL);
		pa_annots(CTX, pdf, &f);
		pa_scan(CTX, pdf, &f);
		pa_font_use(CTX, pdf, &f);
		/* PostScript XObjects, but not forms' PostScript alternatives (counted where the form is drawn). */
		for (int i = 0; i < pdf_array_len(CTX, f.ps_streams); i++)
			f.postscript += !pdf_array_contains(CTX, f.ps_alts, pdf_array_get(CTX, f.ps_streams, i));
		xmp = f.xmp;
		if (xmp)
			pa_xmp_check(CTX, xmp, part, NULL, 0, problem, sizeof problem);
		if (xmp && part >= 2 && !problem[0])
		{
			fz_buffer *raw = pdf_load_stream(CTX, pdf_dict_getp(CTX, pdf_trailer(CTX, pdf), "Root/Metadata"));
			if (pa_xmp_wide(raw))
				fz_strlcpy(problem, "XMP metadata in UTF-16 or UTF-32 (PDF/A-2 and -3 want UTF-8)", sizeof problem);
			fz_drop_buffer(CTX, raw);
		}
		pa_xmp_value(xmp ? xmp : "", "pdfaid:part", pa_part, sizeof pa_part);
		pa_xmp_value(xmp ? xmp : "", "pdfaid:conformance", conformance, sizeof conformance);
		mismatch[0] = 0;
		if (xmp && part == 1)
			pa_info_mismatch(CTX, pdf, xmp, mismatch, sizeof mismatch);

		b = fz_new_buffer(CTX, 1024);
		fz_append_string(CTX, b, "{\"claim\":");
		if (pa_part[0])
		{
			fz_append_printf(CTX, b, "{\"part\":%d,\"conformance\":", atoi(pa_part));
			json_str(CTX, b, conformance);
			fz_append_byte(CTX, b, '}');
		}
		else
			fz_append_string(CTX, b, "null");
		fz_append_printf(CTX, b, ",\"part\":%d,\"encrypted\":%s,\"version\":%s,\"xmp\":%s,\"xmpProblem\":", part,
			f.encrypted ? "true" : "false", f.version ? "true" : "false", xmp ? "true" : "false");
		json_str(CTX, b, problem);
		fz_append_string(CTX, b, ",\"mismatch\":");
		json_str(CTX, b, mismatch);
		fz_append_printf(CTX, b, ",\"intent\":%d,\"badIntent\":%s,\"xfa\":%s,\"needAppearances\":%s", f.oi, f.bad_oi ? "true" : "false",
			f.xfa ? "true" : "false", f.need_ap ? "true" : "false");
		fz_append_printf(CTX, b, ",\"scripts\":%d,\"actions\":%d,\"actionNames\":", f.scripts, f.actions);
		json_str(CTX, b, f.action_names);
		fz_append_printf(CTX, b, ",\"lzw\":%d,\"external\":%d,\"postscript\":%d,\"reference\":%d,\"images\":%d,\"transfer\":%d,\"attachments\":%d,\"layers\":%d,\"objectMetadata\":%d,\"untypedFonts\":%d",
			f.lzw, f.external, f.postscript, f.reference, f.images, f.transfer, f.attachments, f.layers, f.object_meta, f.untyped_fonts);
		fz_append_printf(CTX, b, ",\"gstate\":%d,\"content\":%d,\"limits\":%d,\"boxes\":%d,\"bigBoxes\":%d,\"inherited\":%d,\"widths\":%d,\"glyphs\":%d,"
			"\"ttEncoding\":%d,\"ttEncodingLeft\":%d,\"jpx\":%d,\"transparency\":%d,\"groups\":%d,\"ocg\":%d,\"icc\":%d,\"deep\":%d,"
			"\"annotKinds\":%d,\"annotColours\":%d,\"glyphSets\":%d",
			f.gstate, f.content, f.limits, f.boxes, f.big_boxes, f.inherited, f.widths, f.glyphs, f.tt_encoding, f.tt_encoding_left, f.jpx, f.transparency,
			f.groups, f.ocg, f.icc, f.deep, f.annot_kinds, f.annot_colours, f.glyph_sets);
		pa_json_pages(CTX, b, "glyphPages", &f.glyph_pages);
		pa_json_pages(CTX, b, "limitPages", &f.limit_pages);
		pa_json_pages(CTX, b, "gray", &f.gray);
		pa_json_pages(CTX, b, "rgb", &f.rgb);
		pa_json_pages(CTX, b, "cmyk", &f.cmyk);
		pa_json_pages(CTX, b, "fontPages", &f.font_pages);
		pa_json_pages(CTX, b, "annotTypes", &f.annot_types);
		pa_json_pages(CTX, b, "annotFlags", &f.annot_flags);
		pa_json_pages(CTX, b, "annotAppearances", &f.annot_ap);
		fz_append_string(CTX, b, ",\"fonts\":");
		pa_json_fonts(CTX, b, f.fonts);
		fz_append_byte(CTX, b, '}');
		s = buffer_to_string(CTX, b);
	}
	fz_always(CTX)
	{
		pa_found_drop(CTX, &f);
		fz_drop_buffer(CTX, b);
	}
	fz_catch(CTX)
	{
		FAIL();
		return NULL;
	}
	return s;
}

/* ---- fixing */

static int pa_is_truetype(fz_buffer *buf)
{
	unsigned char *d = buf->data;
	return buf->len > 4 && ((d[0] == 0 && d[1] == 1 && d[2] == 0 && d[3] == 0) || !memcmp(d, "true", 4));
}

/* Embeds a font program in the simple font object `num`: the file at `path`, or (none) MuPDF's own copy of
 * the base 14 font `base14` (none: the one it names). Its widths are taken from the program, so they match it. */
static void pa_embed_font(fz_context *ctx, pdf_document *doc, int num, const char *path, const char *base14)
{
	pdf_obj *font = pdf_load_object(ctx, doc, num), *desc, *file = NULL, *fdict = NULL, *widths = NULL, *copy = NULL;
	fz_buffer *buf = NULL;
	fz_font *prog = NULL;
	pdf_font_desc *fd = NULL;
	fz_var(file);
	fz_var(fdict);
	fz_var(widths);
	fz_var(copy);
	fz_var(buf);
	fz_var(prog);
	fz_var(fd);
	fz_try(ctx)
	{
		const char *name = pdf_dict_get_name(ctx, font, PDF_NAME(BaseFont)), *plus = strchr(name, '+');
		int ttf, first, last, flags;
		fz_rect bbox;
		if (plus && plus - name == 6)
			name = plus + 1;
		if (pdf_name_eq(ctx, pdf_dict_get(ctx, font, PDF_NAME(Subtype)), PDF_NAME(Type0)))
			fz_throw(ctx, FZ_ERROR_ARGUMENT, "not a simple font");
		if (path && *path)
			buf = fz_read_file(ctx, path);
		else
		{
			int len = 0;
			const unsigned char *data = fz_lookup_base14_font(ctx, *base14 ? base14 : pdf_clean_font_name(name), &len);
			if (!data)
				fz_throw(ctx, FZ_ERROR_ARGUMENT, "no font for %s", name);
			buf = fz_new_buffer_from_shared_data(ctx, data, len);
		}
		ttf = pa_is_truetype(buf);
		prog = fz_new_font_from_buffer(ctx, name, buf, 0, 0);

		desc = pdf_dict_get(ctx, font, PDF_NAME(FontDescriptor));
		if (!pdf_is_dict(ctx, desc))
		{
			pdf_obj *nd = pdf_add_new_dict(ctx, doc, 10);
			pdf_dict_put_drop(ctx, font, PDF_NAME(FontDescriptor), nd);
			desc = pdf_dict_get(ctx, font, PDF_NAME(FontDescriptor));
			pdf_dict_put(ctx, desc, PDF_NAME(Type), PDF_NAME(FontDescriptor));
			pdf_dict_put_name(ctx, desc, PDF_NAME(FontName), name);
		}
		bbox = fz_font_bbox(ctx, prog);
		flags = pdf_dict_get_int(ctx, desc, PDF_NAME(Flags));
		if (!flags)
		{
			const char *b14 = *base14 ? base14 : pdf_clean_font_name(name);
			int symbolic = !strcmp(b14, "Symbol") || !strcmp(b14, "ZapfDingbats");
			flags = (symbolic ? 4 : 32) | (fz_font_is_serif(ctx, prog) ? 2 : 0) | (fz_font_is_italic(ctx, prog) ? 64 : 0);
		}
		pdf_dict_put_int(ctx, desc, PDF_NAME(Flags), flags);
		if (!pdf_dict_get(ctx, desc, PDF_NAME(FontBBox)))
			pdf_dict_put_rect(ctx, desc, PDF_NAME(FontBBox), fz_make_rect(bbox.x0 * 1000, bbox.y0 * 1000, bbox.x1 * 1000, bbox.y1 * 1000));
		if (!pdf_dict_get(ctx, desc, PDF_NAME(ItalicAngle)))
			pdf_dict_put_int(ctx, desc, PDF_NAME(ItalicAngle), fz_font_is_italic(ctx, prog) ? -12 : 0);
		if (!pdf_dict_get(ctx, desc, PDF_NAME(Ascent)))
			pdf_dict_put_int(ctx, desc, PDF_NAME(Ascent), (int)(fz_font_ascender(ctx, prog) * 1000));
		if (!pdf_dict_get(ctx, desc, PDF_NAME(Descent)))
			pdf_dict_put_int(ctx, desc, PDF_NAME(Descent), (int)(fz_font_descender(ctx, prog) * 1000));
		if (!pdf_dict_get(ctx, desc, PDF_NAME(CapHeight)))
			pdf_dict_put_int(ctx, desc, PDF_NAME(CapHeight), (int)(fz_font_ascender(ctx, prog) * 700));
		if (!pdf_dict_get(ctx, desc, PDF_NAME(StemV)))
			pdf_dict_put_int(ctx, desc, PDF_NAME(StemV), 80);
		pdf_dict_del(ctx, desc, PDF_NAME(FontFile));
		pdf_dict_del(ctx, desc, PDF_NAME(FontFile2));
		pdf_dict_del(ctx, desc, PDF_NAME(FontFile3));
		fdict = pdf_new_dict(ctx, doc, 2);
		if (ttf)
			pdf_dict_put_int(ctx, fdict, PDF_NAME(Length1), (int64_t)buf->len);
		else
			pdf_dict_put(ctx, fdict, PDF_NAME(Subtype), PDF_NAME(Type1C));
		file = pdf_add_stream(ctx, doc, buf, fdict, 0);
		pdf_dict_put(ctx, desc, ttf ? PDF_NAME(FontFile2) : PDF_NAME(FontFile3), file);
		pdf_dict_put(ctx, font, PDF_NAME(Subtype), ttf ? PDF_NAME(TrueType) : PDF_NAME(Type1));

		/* Widths from the program, for the codes as the font's encoding maps them. Loaded from a copy of the
		 * dictionary: one loaded before (drawing a form field, say) is in MuPDF's store with its stand-in's glyphs. */
		copy = pdf_copy_dict(ctx, font);
		fd = pdf_load_font(ctx, doc, NULL, copy);
		first = pdf_dict_get(ctx, font, PDF_NAME(FirstChar)) ? pdf_dict_get_int(ctx, font, PDF_NAME(FirstChar)) : 32;
		last = pdf_dict_get(ctx, font, PDF_NAME(LastChar)) ? pdf_dict_get_int(ctx, font, PDF_NAME(LastChar)) : 255;
		first = fz_clampi(first, 0, 255);
		last = fz_clampi(last, first, 255);
		widths = pdf_new_array(ctx, doc, last - first + 1);
		for (int code = first; code <= last; code++)
		{
			int gid = pdf_font_cid_to_gid(ctx, fd, code);
			pdf_array_push_int(ctx, widths, gid > 0 ? (int64_t)floorf(fz_advance_glyph(ctx, prog, gid, 0) * 1000 + 0.5f) : 0);
		}
		pdf_dict_put_int(ctx, font, PDF_NAME(FirstChar), first);
		pdf_dict_put_int(ctx, font, PDF_NAME(LastChar), last);
		pdf_dict_put(ctx, font, PDF_NAME(Widths), widths);
		/* A symbolic Type 1 font is drawn through its own symbols whatever encoding it names (MuPDF does so), but
		 * other readers take the encoding as written: WinAnsi on form fields' ZapfDingbats makes check marks
		 * "three", which it hasn't got. The codes are spelled out by glyph name, as they were drawn. */
		if (!ttf && (flags & 4))
		{
			pdf_obj *enc = pdf_dict_put_dict(ctx, font, PDF_NAME(Encoding), 2), *diff;
			int next = -1;
			pdf_dict_put(ctx, enc, PDF_NAME(Type), PDF_NAME(Encoding));
			diff = pdf_dict_put_array(ctx, enc, PDF_NAME(Differences), last - first + 2);
			for (int code = first; code <= last; code++)
			{
				int gid = pdf_font_cid_to_gid(ctx, fd, code);
				char glyph[64];
				if (gid <= 0)
					continue;
				fz_get_glyph_name(ctx, prog, gid, glyph, sizeof glyph);
				if (!glyph[0] || !strcmp(glyph, ".notdef"))
					continue;
				if (code != next)
					pdf_array_push_int(ctx, diff, code);
				pdf_array_push_name(ctx, diff, glyph);
				next = code + 1;
			}
		}
	}
	fz_always(ctx)
	{
		pdf_drop_font(ctx, fd);
		pdf_drop_obj(ctx, copy);
		fz_drop_font(ctx, prog);
		fz_drop_buffer(ctx, buf);
		pdf_drop_obj(ctx, widths);
		pdf_drop_obj(ctx, file);
		pdf_drop_obj(ctx, fdict);
		pdf_drop_obj(ctx, font);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* One annotation's dictionary as PDF/A wants it: it prints, has its normal appearance only, and (part 3) its attached
 * file is described. 0 when it should go instead: a forbidden kind, one never shown, or (part 2) a file that isn't a PDF. */
static int pa_fix_annot_dict(fz_context *ctx, pdf_document *doc, pa_found *f, pdf_obj *obj, int *printed, const char *now)
{
	pdf_obj *st = pdf_dict_get(ctx, obj, PDF_NAME(Subtype)), *fs = pdf_dict_get(ctx, obj, PDF_NAME(FS));
	int flags = pdf_dict_get_int(ctx, obj, PDF_NAME(F));
	if (!pdf_is_dict(ctx, obj) || pdf_name_eq(ctx, st, PDF_NAME(Popup)))
		return 1;
	if (pa_bad_annot_type(ctx, st, f->part) || (flags & (PDF_ANNOT_IS_INVISIBLE | PDF_ANNOT_IS_HIDDEN | PDF_ANNOT_IS_NO_VIEW)) ||
		(pdf_name_eq(ctx, st, PDF_NAME(FileAttachment)) && f->part == 2 && !pa_file_is_pdfa(ctx, fs)) ||
		(f->part == 1 && !pa_annot_kind_14(ctx, st) && !pdf_dict_getp(ctx, obj, "AP/N")))
		return 0;
	if (f->part == 1 && !pa_annot_kind_14(ctx, st))
	{
		/* Drawn by its look alone: a stamp shows it the same. */
		pdf_dict_put(ctx, obj, PDF_NAME(Subtype), PDF_NAME(Stamp));
		f->annot_kinds++;
	}
	if (pdf_name_eq(ctx, st, PDF_NAME(FileAttachment)) && f->part == 3 && fs)
	{
		pa_file_complete(ctx, f, fs, now);
		if (!pa_associated(ctx, f, fs))
			pa_af_add(ctx, doc, obj, fs);
	}
	if (!(flags & PDF_ANNOT_IS_PRINT) || (flags & PDF_ANNOT_IS_TOGGLE_NO_VIEW))
	{
		pdf_dict_put_int(ctx, obj, PDF_NAME(F), (flags | PDF_ANNOT_IS_PRINT) & ~PDF_ANNOT_IS_TOGGLE_NO_VIEW);
		(*printed)++;
	}
	pa_del(ctx, pdf_dict_get(ctx, obj, PDF_NAME(AP)), PDF_NAME(D));
	pa_del(ctx, pdf_dict_get(ctx, obj, PDF_NAME(AP)), PDF_NAME(R));
	if (pa_button_stream(ctx, obj))
		pa_button_states(ctx, obj);
	else if (pa_states_look(ctx, obj))
		pdf_dict_put(ctx, pdf_dict_get(ctx, obj, PDF_NAME(AP)), PDF_NAME(N), pa_states_look(ctx, obj));
	return 1;
}

/* Takes a form field's widget out of the form (its parent's Kids, or the form's Fields), and a parent it leaves
 * with no kids with it. */
static void pa_remove_field(fz_context *ctx, pdf_document *doc, pdf_obj *widget, int depth)
{
	pdf_obj *parent = pdf_dict_get(ctx, widget, PDF_NAME(Parent));
	pdf_obj *list = parent ? pdf_dict_get(ctx, parent, PDF_NAME(Kids)) : pdf_dict_getp(ctx, pdf_trailer(ctx, doc), "Root/AcroForm/Fields");
	if (depth > 16)
		return;
	for (int i = pdf_array_len(ctx, list) - 1; i >= 0; i--)
		if (pdf_resolve_indirect(ctx, pdf_array_get(ctx, list, i)) == pdf_resolve_indirect(ctx, widget))
			pdf_array_delete(ctx, list, i);
	if (parent && pdf_array_len(ctx, list) == 0)
		pa_remove_field(ctx, doc, parent, depth + 1);
}

/* Draws an annotation's normal appearance where it has none (or always, `force`), as MuPDF draws that kind. */
static void pa_draw(fz_context *ctx, pdf_annot *a, int force, int *made)
{
	pdf_obj *obj = pdf_annot_obj(ctx, a), *st = pdf_dict_get(ctx, obj, PDF_NAME(Subtype));
	if (!force && (pdf_name_eq(ctx, st, PDF_NAME(Link)) || pdf_name_eq(ctx, st, PDF_NAME(Popup)) || pa_zero_rect(ctx, obj) || pdf_dict_getp(ctx, obj, "AP/N")))
		return;
	fz_try(ctx)
	{
		pdf_annot_request_resynthesis(ctx, a);
		pdf_update_annot(ctx, a);
		if (pdf_dict_getp(ctx, obj, "AP/N"))
			(*made)++;
		/* Made fresh: only its normal appearance stays. */
		pa_del(ctx, pdf_dict_get(ctx, obj, PDF_NAME(AP)), PDF_NAME(D));
		pa_del(ctx, pdf_dict_get(ctx, obj, PDF_NAME(AP)), PDF_NAME(R));
	}
	fz_catch(ctx)
	{
		fz_rethrow_if(ctx, FZ_ERROR_TRYLATER);
		fz_ignore_error(ctx); /* a kind MuPDF can't draw: listed as left */
	}
}

/* Annotations as PDF/A wants them. The page's own list first (MuPDF keeps links and form fields apart from the other
 * annotations), then appearances drawn where missing, and for form fields that asked the reader to draw them. */
static void pa_fix_annots(fz_context *ctx, pdf_document *doc, pa_found *f, int *removed, int *printed, int *made, int *blank, const char *now)
{
	int pages = pdf_count_pages(ctx, doc), redraw = f->need_ap;
	pdf_page *page = NULL;
	fz_var(page);
	for (int i = 0; i < pages; i++)
	{
		pdf_obj *annots = pdf_dict_get(ctx, pdf_lookup_page_obj(ctx, doc, i), PDF_NAME(Annots));
		for (int k = pdf_array_len(ctx, annots) - 1; k >= 0; k--)
		{
			pdf_obj *a = pdf_array_get(ctx, annots, k);
			if (pa_fix_annot_dict(ctx, doc, f, a, printed, now))
				continue;
			/* A hidden form field goes from the form too, not only from the page. */
			if (pdf_name_eq(ctx, pdf_dict_get(ctx, a, PDF_NAME(Subtype)), PDF_NAME(Widget)))
				pa_remove_field(ctx, doc, a, 0);
			pdf_array_delete(ctx, annots, k);
			(*removed)++;
		}
		if (!pdf_array_len(ctx, annots))
			continue;
		fz_try(ctx)
		{
			page = pdf_load_page(ctx, doc, i);
			for (pdf_annot *a = pdf_first_annot(ctx, page); a; a = pdf_next_annot(ctx, a))
				pa_draw(ctx, a, 0, made);
			for (pdf_annot *w = pdf_first_widget(ctx, page); w; w = pdf_next_widget(ctx, w))
				pa_draw(ctx, w, redraw, made);
		}
		fz_always(ctx)
		{
			fz_drop_page(ctx, (fz_page *)page);
			page = NULL;
		}
		fz_catch(ctx)
			fz_rethrow(ctx);
		/* Kinds MuPDF can't draw: an empty look. Buttons it drew with one look: that under their state's name. */
		for (int k = 0; k < pdf_array_len(ctx, annots); k++)
		{
			pdf_obj *a = pdf_array_get(ctx, annots, k), *st = pdf_dict_get(ctx, a, PDF_NAME(Subtype));
			if (pa_button_stream(ctx, a))
				pa_button_states(ctx, a);
			if (pdf_is_dict(ctx, a) && !pdf_dict_getp(ctx, a, "AP/N") && !pdf_name_eq(ctx, st, PDF_NAME(Link)) && !pdf_name_eq(ctx, st, PDF_NAME(Popup)) && !pa_zero_rect(ctx, a))
			{
				pa_blank_look(ctx, doc, a);
				(*blank)++;
			}
		}
	}
	if (redraw)
		pa_del(ctx, pdf_dict_getp(ctx, pdf_trailer(ctx, doc), "Root/AcroForm"), PDF_NAME(NeedAppearances));
}

static pdf_obj *pa_icc(fz_context *ctx, pdf_document *doc, fz_colorspace *cs)
{
	pdf_obj *dict = NULL, *ref = NULL;
	fz_buffer *icc = NULL;
#if FZ_ENABLE_ICC
	icc = cs->u.icc.buffer;
#endif
	if (!icc)
		fz_throw(ctx, FZ_ERROR_ARGUMENT, "no colour profile");
	dict = pdf_new_dict(ctx, doc, 1);
	fz_try(ctx)
	{
		pdf_dict_put_int(ctx, dict, PDF_NAME(N), cs->n);
		ref = pdf_add_stream(ctx, doc, icc, dict, 0);
	}
	fz_always(ctx)
		pdf_drop_obj(ctx, dict);
	fz_catch(ctx)
		fz_rethrow(ctx);
	return ref;
}

static void pa_add_intent(fz_context *ctx, pdf_document *doc, pa_found *f, int cmyk)
{
	pdf_obj *root = pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Root)), *list, *oi, *old, *good = NULL, *profile = NULL;
	int good_n = 0;
	/* A PDF/A intent whose profile PDF/A takes (the intents were wrong only beside it: a PDF/X one with another
	 * profile, say) stays, with its profile; PDF/A-1 keeps it only for the colours the document uses. */
	old = pdf_dict_get(ctx, root, PDF_NAME(OutputIntents));
	for (int i = 0; i < pdf_array_len(ctx, old) && !good; i++)
	{
		pdf_obj *o = pdf_array_get(ctx, old, i), *p = pdf_dict_get(ctx, o, PDF_NAME(DestOutputProfile));
		int k;
		if (!strcmp(pdf_dict_get_name(ctx, o, PDF_NAME(S)), "GTS_PDFA1") && pdf_is_stream(ctx, p) && (k = pa_profile_ok(ctx, p, f->part)) &&
			(f->part > 1 || k == (cmyk ? 4 : 3)))
			good = o, good_n = k;
	}
	profile = good ? pdf_keep_obj(ctx, pdf_dict_get(ctx, good, PDF_NAME(DestOutputProfile))) : pa_icc(ctx, doc, cmyk ? fz_device_cmyk(ctx) : fz_device_rgb(ctx));
	fz_try(ctx)
	{
		/* Other PDF/A intents give way; PDF/X ones stay if they have no profile of their own, or this one. */
		old = pdf_keep_obj(ctx, old);
		pdf_keep_obj(ctx, good);
		list = pdf_dict_put_array(ctx, root, PDF_NAME(OutputIntents), 1);
		if (good)
			pdf_array_push_drop(ctx, list, good);
		for (int i = 0; i < pdf_array_len(ctx, old); i++)
		{
			pdf_obj *o = pdf_array_get(ctx, old, i), *p = pdf_dict_get(ctx, o, PDF_NAME(DestOutputProfile));
			if (strcmp(pdf_dict_get_name(ctx, o, PDF_NAME(S)), "GTS_PDFA1") && (!p || pdf_resolve_indirect(ctx, p) == pdf_resolve_indirect(ctx, profile)))
			{
				pdf_dict_dels(ctx, o, "DestOutputProfileRef");
				pdf_array_push(ctx, list, o);
			}
		}
		pdf_drop_obj(ctx, old);
		if (good)
			break;
		oi = pdf_array_push_dict(ctx, list, 6);
		pdf_dict_put(ctx, oi, PDF_NAME(Type), PDF_NAME(OutputIntent));
		pdf_dict_put_name(ctx, oi, PDF_NAME(S), "GTS_PDFA1");
		pdf_dict_put_text_string(ctx, oi, PDF_NAME(OutputConditionIdentifier), cmyk ? "CGATS TR 001" : "sRGB IEC61966-2.1");
		pdf_dict_put_text_string(ctx, oi, PDF_NAME(Info), cmyk ? "U.S. Web Coated (SWOP)" : "sRGB IEC61966-2.1");
		pdf_dict_puts_drop(ctx, oi, "RegistryName", pdf_new_text_string(ctx, "http://www.color.org"));
		pdf_dict_put(ctx, oi, PDF_NAME(DestOutputProfile), profile);
	}
	fz_always(ctx)
		pdf_drop_obj(ctx, profile);
	fz_catch(ctx)
		fz_rethrow(ctx);
	f->oi = good ? good_n : cmyk ? 4 : 3;
	f->bad_oi = 0;
}

/* Default colour spaces where device colours are used that the output intent doesn't cover. */
static int pa_add_defaults(fz_context *ctx, pdf_document *doc, pa_found *f)
{
	pdf_obj *spaces[3] = { NULL, NULL, NULL };
	int added = 0, n = pdf_array_len(ctx, f->owners);
	static const char *names[3] = { "DefaultGray", "DefaultRGB", "DefaultCMYK" };
	fz_var(spaces);
	fz_try(ctx)
	{
		for (int i = 0; i < n; i++)
		{
			pdf_obj *entry = pdf_array_get(ctx, f->owners, i), *res = pdf_array_get(ctx, entry, 0), *cs;
			int mask = pdf_array_get_int(ctx, entry, 1), kind = pdf_array_get_int(ctx, entry, 2);
			if (kind == 2)
			{
				/* A transparency group's blending space. */
				int k = mask & PA_GRAY ? 0 : mask & PA_RGB ? 1 : 2;
				if (!spaces[k])
				{
					fz_colorspace *dev = k == 0 ? fz_device_gray(ctx) : k == 1 ? fz_device_rgb(ctx) : fz_device_cmyk(ctx);
					pdf_obj *icc = pa_icc(ctx, doc, dev), *arr = pdf_new_array(ctx, doc, 2);
					pdf_array_push(ctx, arr, PDF_NAME(ICCBased));
					pdf_array_push_drop(ctx, arr, icc);
					spaces[k] = pdf_add_object_drop(ctx, doc, arr);
				}
				pdf_dict_put(ctx, pdf_dict_get(ctx, res, PDF_NAME(Group)), PDF_NAME(CS), spaces[k]);
				added++;
				continue;
			}
			if (!kind)
			{
				/* No resources at all: the owner gets its own. */
				pdf_obj *own = pdf_dict_get(ctx, res, PDF_NAME(Resources));
				res = pdf_is_dict(ctx, own) ? own : pdf_dict_put_dict(ctx, res, PDF_NAME(Resources), 1);
			}
			cs = pdf_dict_get(ctx, res, PDF_NAME(ColorSpace));
			if (!pdf_is_dict(ctx, cs))
				cs = pdf_dict_put_dict(ctx, res, PDF_NAME(ColorSpace), 1);
			for (int k = 0; k < 3; k++)
			{
				if (!(mask & (1 << k)) || pdf_dict_gets(ctx, cs, names[k]))
					continue;
				if (!spaces[k])
				{
					fz_colorspace *dev = k == 0 ? fz_device_gray(ctx) : k == 1 ? fz_device_rgb(ctx) : fz_device_cmyk(ctx);
					pdf_obj *icc = pa_icc(ctx, doc, dev), *arr = pdf_new_array(ctx, doc, 2);
					pdf_array_push(ctx, arr, PDF_NAME(ICCBased));
					pdf_array_push_drop(ctx, arr, icc);
					spaces[k] = pdf_add_object_drop(ctx, doc, arr);
				}
				pdf_dict_puts(ctx, cs, names[k], spaces[k]);
				added++;
			}
		}
	}
	fz_always(ctx)
		for (int k = 0; k < 3; k++)
			pdf_drop_obj(ctx, spaces[k]);
	fz_catch(ctx)
		fz_rethrow(ctx);
	return added;
}

/* Copies property `prop` ("dc:rights") from an XMP packet as an element: an element as it is, an attribute (on
 * rdf:Description) as <prop>value</prop>. */
static void pa_copy_prop(fz_context *ctx, fz_buffer *b, const char *xmp, const char *prop)
{
	size_t n = strlen(prop);
	for (const char *p = strstr(xmp, prop); p; p = strstr(p + n, prop))
	{
		const char *after = p + n, *q;
		if (p > xmp && p[-1] == '<' && (*after == '>' || *after == '/' || *after == ' ' || *after == '\t' || *after == '\r' || *after == '\n'))
		{
			const char *gt = strchr(after, '>'), *end;
			char close[80];
			if (!gt)
				return;
			if (gt[-1] == '/')
				end = gt + 1;
			else
			{
				fz_snprintf(close, sizeof close, "</%s>", prop);
				if (!(end = strstr(gt, close)))
					return;
				end += strlen(close);
			}
			fz_append_data(ctx, b, p - 1, end - (p - 1));
			fz_append_byte(ctx, b, '\n');
			return;
		}
		if (p > xmp && (p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\r' || p[-1] == '\n'))
		{
			char quote;
			const char *end;
			for (q = after; *q == ' ' || *q == '\t' || *q == '\r' || *q == '\n'; q++)
				;
			if (*q != '=')
				continue;
			for (q++; *q == ' ' || *q == '\t' || *q == '\r' || *q == '\n'; q++)
				;
			quote = *q++;
			if ((quote != '"' && quote != '\'') || !(end = strchr(q, quote)))
				return;
			fz_append_printf(ctx, b, "<%s>", prop);
			fz_append_data(ctx, b, q, end - q);
			fz_append_printf(ctx, b, "</%s>\n", prop);
			return;
		}
	}
}

/* Standard properties an XMP packet may have beyond what the document information holds: kept when it's rewritten,
 * if they hold values of their type (and the part has them: xmp:Label and Rating came with PDF/A-2). */
static const char *pa_kept_props[] = {
	"dc:rights", "dc:subject", "dc:language", "dc:publisher", "dc:contributor", "dc:date", "dc:identifier", "dc:source",
	"dc:relation", "dc:coverage", "dc:type", "xmpRights:Marked", "xmpRights:WebStatement", "xmpRights:UsageTerms",
	"xmpRights:Owner", "xmpRights:Certificate", "xmpMM:DocumentID", "xmpMM:InstanceID", "xmpMM:VersionID",
	"xmpMM:RenditionClass", "xmp:Label", "xmp:Rating", "xmp:Nickname", NULL
};

/* XMP metadata written from the document information, saying PDF/A-`part` level b; standard properties the old
 * packet had beyond that (rights, subjects, document IDs) are kept. */
static void pa_write_xmp(fz_context *ctx, pdf_document *doc, int part, const char *now_iso)
{
	pdf_obj *trailer = pdf_trailer(ctx, doc), *root = pdf_dict_get(ctx, trailer, PDF_NAME(Root));
	pdf_obj *info = pdf_dict_get(ctx, trailer, PDF_NAME(Info)), *dict = NULL, *ref = NULL;
	fz_buffer *b = fz_new_buffer(ctx, 2048);
	char *old = NULL;
	pa_xdoc *olddom = NULL;
	fz_var(dict);
	fz_var(ref);
	fz_var(old);
	fz_var(olddom);
	fz_try(ctx)
	{
		const char *v;
		char iso[40];
		pa_xnode *rdf;
		old = pa_xmp(ctx, doc);
		olddom = old ? pa_parse_xmp(ctx, old) : NULL;
		rdf = pa_rdf(pa_xroot(olddom));
		for (size_t i = 0; pdf_is_dict(ctx, info) && i < nelem(pa_info_keys); i++)
		{
			pdf_obj *o = pdf_dict_gets(ctx, info, pa_info_keys[i][0]);
			int dv[6];
			char tz[8], full[40];
			if (!o)
				continue;
			/* Not text, empty (the XMP then has nothing to match it), or a date that can't be read: it goes. */
			if (!pdf_is_string(ctx, o) || !*pdf_to_text_string(ctx, o) || (i >= 6 && !pa_pdf_date(pdf_to_text_string(ctx, o), dv, tz)))
				pdf_dict_dels(ctx, info, pa_info_keys[i][0]);
			else if (i >= 6)
			{
				if (!strcmp(tz, "Z"))
					fz_snprintf(full, sizeof full, "D:%04d%02d%02d%02d%02d%02dZ", dv[0], dv[1], dv[2], dv[3], dv[4], dv[5]);
				else
					fz_snprintf(full, sizeof full, "D:%04d%02d%02d%02d%02d%02d%.3s'%.2s'", dv[0], dv[1], dv[2], dv[3], dv[4], dv[5], tz, tz + 4);
				pdf_dict_puts_drop(ctx, info, pa_info_keys[i][0], pdf_new_text_string(ctx, full));
			}
		}
		fz_append_string(ctx, b, "<?xpacket begin=\"\xEF\xBB\xBF\" id=\"W5M0MpCehiHzreSzNTczkc9d\"?>\n"
			"<x:xmpmeta xmlns:x=\"adobe:ns:meta/\">\n<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">\n"
			"<rdf:Description rdf:about=\"\" xmlns:pdfaid=\"http://www.aiim.org/pdfa/ns/id/\" xmlns:dc=\"http://purl.org/dc/elements/1.1/\""
			" xmlns:xmp=\"http://ns.adobe.com/xap/1.0/\" xmlns:pdf=\"http://ns.adobe.com/pdf/1.3/\""
			" xmlns:xmpRights=\"http://ns.adobe.com/xap/1.0/rights/\" xmlns:xmpMM=\"http://ns.adobe.com/xap/1.0/mm/\">\n");
		fz_append_printf(ctx, b, "<pdfaid:part>%d</pdfaid:part>\n<pdfaid:conformance>B</pdfaid:conformance>\n<dc:format>application/pdf</dc:format>\n", part);
		if (*(v = pdf_dict_get_text_string(ctx, info, PDF_NAME(Title))))
		{
			fz_append_string(ctx, b, "<dc:title><rdf:Alt><rdf:li xml:lang=\"x-default\">");
			pa_xml_escape(ctx, b, v);
			fz_append_string(ctx, b, "</rdf:li></rdf:Alt></dc:title>\n");
		}
		if (*(v = pdf_dict_get_text_string(ctx, info, PDF_NAME(Author))))
		{
			fz_append_string(ctx, b, "<dc:creator><rdf:Seq><rdf:li>");
			pa_xml_escape(ctx, b, v);
			fz_append_string(ctx, b, "</rdf:li></rdf:Seq></dc:creator>\n");
		}
		if (*(v = pdf_dict_get_text_string(ctx, info, PDF_NAME(Subject))))
		{
			fz_append_string(ctx, b, "<dc:description><rdf:Alt><rdf:li xml:lang=\"x-default\">");
			pa_xml_escape(ctx, b, v);
			fz_append_string(ctx, b, "</rdf:li></rdf:Alt></dc:description>\n");
		}
		if (*(v = pdf_dict_get_text_string(ctx, info, PDF_NAME(Keywords))))
		{
			fz_append_string(ctx, b, "<pdf:Keywords>");
			pa_xml_escape(ctx, b, v);
			fz_append_string(ctx, b, "</pdf:Keywords>\n");
		}
		if (*(v = pdf_dict_get_text_string(ctx, info, PDF_NAME(Producer))))
		{
			fz_append_string(ctx, b, "<pdf:Producer>");
			pa_xml_escape(ctx, b, v);
			fz_append_string(ctx, b, "</pdf:Producer>\n");
		}
		if (*(v = pdf_dict_get_text_string(ctx, info, PDF_NAME(Creator))))
		{
			fz_append_string(ctx, b, "<xmp:CreatorTool>");
			pa_xml_escape(ctx, b, v);
			fz_append_string(ctx, b, "</xmp:CreatorTool>\n");
		}
		pa_iso_date(pdf_dict_get_text_string(ctx, info, PDF_NAME(CreationDate)), iso, sizeof iso);
		if (iso[0])
			fz_append_printf(ctx, b, "<xmp:CreateDate>%s</xmp:CreateDate>\n", iso);
		pa_iso_date(pdf_dict_get_text_string(ctx, info, PDF_NAME(ModDate)), iso, sizeof iso);
		if (iso[0])
			fz_append_printf(ctx, b, "<xmp:ModifyDate>%s</xmp:ModifyDate>\n", iso);
		if (now_iso && *now_iso)
			fz_append_printf(ctx, b, "<xmp:MetadataDate>%s</xmp:MetadataDate>\n", now_iso);
		/* As written, where the old packet binds the prefix to the schema and the value is of the property's type. */
		for (int i = 0; rdf && pa_kept_props[i]; i++)
			if (pa_xmp_has_good(ctx, rdf, part, pa_kept_props[i]))
				pa_copy_prop(ctx, b, old, pa_kept_props[i]);
		fz_append_string(ctx, b, "</rdf:Description>\n</rdf:RDF>\n</x:xmpmeta>\n<?xpacket end=\"w\"?>");
		/* Trapped would need its own XMP property: the information entry goes instead. */
		if (pdf_is_dict(ctx, info))
			pdf_dict_dels(ctx, info, "Trapped");
		dict = pdf_new_dict(ctx, doc, 2);
		pdf_dict_put(ctx, dict, PDF_NAME(Type), PDF_NAME(Metadata));
		pdf_dict_put(ctx, dict, PDF_NAME(Subtype), PDF_NAME(XML));
		ref = pdf_add_stream(ctx, doc, b, dict, 0);
		pdf_dict_put(ctx, root, PDF_NAME(Metadata), ref);
	}
	fz_always(ctx)
	{
		pa_xdrop(ctx, olddom);
		fz_free(ctx, old);
		pdf_drop_obj(ctx, ref);
		pdf_drop_obj(ctx, dict);
		fz_drop_buffer(ctx, b);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

static void pa_ensure_id(fz_context *ctx, pdf_document *doc)
{
	pdf_obj *trailer = pdf_trailer(ctx, doc), *id;
	unsigned char digest[16];
	fz_md5 md5;
	int64_t t = (int64_t)time(NULL);
	if (pdf_is_array(ctx, pdf_dict_get(ctx, trailer, PDF_NAME(ID))))
		return;
	fz_md5_init(&md5);
	fz_md5_update(&md5, (unsigned char *)&t, sizeof t);
	fz_md5_update(&md5, (unsigned char *)&doc, sizeof doc);
	fz_md5_final(&md5, digest);
	id = pdf_dict_put_array(ctx, trailer, PDF_NAME(ID), 2);
	pdf_array_push_string(ctx, id, (char *)digest, 16);
	pdf_array_push_string(ctx, id, (char *)digest, 16);
}

/* Fonts the content scan found not in the file that MuPDF has (base 14): its copies go in. */
static void pa_embed_base14(fz_context *ctx, pdf_document *doc, pa_found *f, int *embedded, int *failed)
{
	for (int i = 0; i < pdf_array_len(ctx, f->fonts); i++)
	{
		pdf_obj *font = pdf_array_get(ctx, f->fonts, i);
		const char *name = pdf_dict_get_name(ctx, font, PDF_NAME(BaseFont)), *plus = strchr(name, '+'), *clean;
		int len = 0;
		if (plus && plus - name == 6)
			name = plus + 1;
		clean = pdf_clean_font_name(name);
		if (pdf_to_num(ctx, font) <= 0 || pdf_name_eq(ctx, pdf_dict_get(ctx, font, PDF_NAME(Subtype)), PDF_NAME(Type0)) || !fz_lookup_base14_font(ctx, clean, &len))
			continue;
		fz_try(ctx)
		{
			pa_embed_font(ctx, doc, pdf_to_num(ctx, font), "", clean);
			(*embedded)++;
		}
		fz_catch(ctx)
		{
			fz_rethrow_if(ctx, FZ_ERROR_TRYLATER);
			fz_ignore_error(ctx);
			(*failed)++;
		}
	}
}

/* A new signature's look as PDF/A-`part` wants it (signing a file that says it's PDF/A): it prints, has its normal
 * look only, MuPDF's copies of base 14 fonts it uses go in, and its device colours are covered. Inside the
 * signing's revision, so the signature covers it. */
static void pa_keep_look(fz_context *ctx, pdf_document *doc, pdf_obj *a, int part)
{
	pa_found f;
	pa_proc *p = NULL;
	int printed = 0, embedded = 0, failed = 0;
	memset(&f, 0, sizeof f);
	fz_var(p);
	fz_try(ctx)
	{
		pa_init(ctx, doc, &f, part, 2);
		f.oi = pa_output_intent(ctx, doc, &f.bad_oi, part);
		pa_fix_annot_dict(ctx, doc, &f, a, &printed, NULL);
		p = pa_new_proc(ctx, doc, &f);
		pa_appearance(ctx, p, a);
		pdf_close_processor(ctx, &p->super);
		pa_embed_base14(ctx, doc, &f, &embedded, &failed);
		if (part >= 2)
			pa_add_defaults(ctx, doc, &f);
	}
	fz_always(ctx)
	{
		if (p)
			pdf_drop_processor(ctx, &p->super);
		pa_found_drop(ctx, &f);
	}
	fz_catch(ctx)
		fz_rethrow(ctx);
}

/* Makes the document conform to PDF/A-`part` (1, 2 or 3) level b as far as it can. `fonts`: lines
 * "num\tpath\tbase14" of fonts to embed (no path: MuPDF's own copy of that base 14 font). `now`: the time as a PDF date and as XMP writes it
 * ("D:...\tYYYY-MM-DDThh:mm:ss+hh:mm"). Returns JSON: what was done. The caller saves without encryption. */
char *fo_pdfa_fix(fo_ctx *c, fo_doc *d, int part, const char *fonts, const char *now, int keep)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	fz_buffer *b = NULL;
	char *s = NULL, pdf_now[40] = "", iso_now[40] = "";
	pa_found f;
	if (!pdf)
	{
		snprintf(c->err, sizeof c->err, "not a PDF");
		return NULL;
	}
	if (now)
	{
		const char *tab = strchr(now, '\t');
		fz_strlcpy(pdf_now, now, tab && (size_t)(tab - now) < sizeof pdf_now ? (size_t)(tab - now) + 1 : sizeof pdf_now);
		if (tab)
			fz_strlcpy(iso_now, tab + 1, sizeof iso_now);
	}
	int embedded = 0, font_failed = 0, removed = 0, printed = 0, made = 0, blank = 0, defaults = 0, intent = 0;
	memset(&f, 0, sizeof f);
	fz_var(b);
	fz_var(embedded);
	fz_var(font_failed);
	fz_try(CTX)
	{
		pa_init(CTX, pdf, &f, part, keep ? 2 : 1);
		/* The document itself (keeping it PDF/A as it's saved): one undo step. */
		if (keep)
			pdf_begin_operation(CTX, pdf, "Keep it PDF/A");
		/* Fonts first, before anything loads them as they were. */
		for (const char *line = fonts; line && *line;)
		{
			const char *end = strchr(line, '\n'), *tab = strchr(line, '\t'), *tab2 = NULL;
			char path[1024] = "", base14[64] = "";
			int num = atoi(line);
			if (!end)
				end = line + strlen(line);
			if (tab && tab < end)
			{
				tab2 = memchr(tab + 1, '\t', end - tab - 1);
				fz_strlcpy(path, tab + 1, fz_mini((int)((tab2 ? tab2 : end) - tab), (int)sizeof path));
				if (tab2)
					fz_strlcpy(base14, tab2 + 1, fz_mini((int)(end - tab2), (int)sizeof base14));
			}
			fz_try(CTX)
			{
				pa_embed_font(CTX, pdf, num, path, base14);
				embedded++;
			}
			fz_catch(CTX)
			{
				fz_rethrow_if(CTX, FZ_ERROR_TRYLATER);
				fz_ignore_error(CTX);
				font_failed++;
			}
			line = *end ? end + 1 : end;
		}
		pa_catalog(CTX, pdf, &f);
		pa_objects(CTX, pdf, &f, NULL);
		pa_files(CTX, pdf, &f, pdf_now);
		pa_fix_annots(CTX, pdf, &f, &removed, &printed, &made, &blank, pdf_now);
		if (!f.oi || f.bad_oi)
		{
			/* PDF/A-1 has no default colour spaces: a CMYK document gets a CMYK intent. */
			int cmyk = 0;
			if (part == 1)
			{
				pa_found pre;
				memset(&pre, 0, sizeof pre);
				fz_try(CTX)
				{
					pa_init(CTX, pdf, &pre, part, 0);
					pa_scan(CTX, pdf, &pre);
					cmyk = pre.cmyk.n > 0 && pre.rgb.n == 0;
				}
				fz_always(CTX)
					pa_found_drop(CTX, &pre);
				fz_catch(CTX)
					fz_rethrow(CTX);
			}
			pa_add_intent(CTX, pdf, &f, cmyk);
			intent = 1;
		}
		/* PDF/A-1: comment colours only with an RGB intent (their looks are drawn already). */
		if (part == 1 && f.oi != 3)
			for (int i = 0; i < pdf_count_pages(CTX, pdf); i++)
			{
				pdf_obj *annots = pdf_dict_get(CTX, pdf_lookup_page_obj(CTX, pdf, i), PDF_NAME(Annots));
				for (int k = 0; k < pdf_array_len(CTX, annots); k++)
				{
					pdf_obj *a = pdf_array_get(CTX, annots, k);
					if (pdf_dict_get(CTX, a, PDF_NAME(C)) || pdf_dict_get(CTX, a, PDF_NAME(IC)))
						f.annot_colours++;
					pa_del(CTX, a, PDF_NAME(C));
					pa_del(CTX, a, PDF_NAME(IC));
				}
			}
		/* Colours: with the intent in place, what's still uncovered gets a default colour space. */
		pdf_drop_obj(CTX, f.owners);
		f.owners = pdf_new_array(CTX, pdf, 4);
		f.inherited = 0;
		pdf_drop_obj(CTX, f.inherits);
		f.inherits = pdf_new_array(CTX, pdf, 4);
		pa_scan(CTX, pdf, &f);
		defaults = pa_add_defaults(CTX, pdf, &f);
		pa_give_resources(CTX, &f);
		pa_font_use(CTX, pdf, &f);
		/* Appearances drawn above can use fonts not in the file (Helvetica for form fields): MuPDF's copies go in. */
		pa_embed_base14(CTX, pdf, &f, &embedded, &font_failed);
		/* Keeping (the document itself, saved after): the XMP only where it must change, so as little as can be does. */
		if (keep)
		{
			char claim[16] = "", mismatch[128] = "", why[8];
			fz_buffer *raw = f.xmp ? pdf_load_stream(CTX, pdf_dict_getp(CTX, pdf_trailer(CTX, pdf), "Root/Metadata")) : NULL;
			int wide = raw && pa_xmp_wide(raw);
			fz_drop_buffer(CTX, raw);
			if (f.xmp)
			{
				pa_xmp_value(f.xmp, "pdfaid:part", claim, sizeof claim);
				if (part == 1)
					pa_info_mismatch(CTX, pdf, f.xmp, mismatch, sizeof mismatch);
			}
			if (!f.xmp || atoi(claim) != part || mismatch[0] || (wide && part >= 2) || !pa_xmp_check(CTX, f.xmp, part, NULL, 0, why, sizeof why))
				pa_write_xmp(CTX, pdf, part, iso_now);
		}
		else
			pa_write_xmp(CTX, pdf, part, iso_now);
		pa_ensure_id(CTX, pdf);
		if (keep)
			pdf_end_operation(CTX, pdf);

		b = fz_new_buffer(CTX, 256);
		fz_append_printf(CTX, b, "{\"fonts\":%d,\"fontsFailed\":%d,\"scripts\":%d,\"actions\":%d,\"annotsRemoved\":%d,\"annotsPrinted\":%d,\"appearances\":%d,"
			"\"attachments\":%d,\"lzw\":%d,\"lzwLeft\":%d,\"external\":%d,\"postscript\":%d,\"reference\":%d,\"images\":%d,\"transfer\":%d,\"layers\":%d,"
			"\"intent\":%s,\"defaults\":%d,\"xfa\":%s,\"encrypted\":%s,\"objectMetadata\":%d,\"glyphLists\":%d,\"untypedFonts\":%d,",
			embedded, font_failed, f.scripts, f.actions, removed, printed, made, f.attachments, f.lzw - f.lzw_left, f.lzw_left, f.external,
			f.postscript, f.reference, f.images, f.transfer, f.layers, intent ? "true" : "false", defaults, f.xfa ? "true" : "false",
			f.encrypted ? "true" : "false", f.object_meta, f.glyph_lists, f.untyped_fonts);
		fz_append_printf(CTX, b, "\"blank\":%d,\"gstate\":%d,\"boxes\":%d,\"inherited\":%d,\"signatures\":%d,\"widths\":%d,\"ttEncoding\":%d,\"jpx\":%d,"
			"\"groups\":%d,\"ocg\":%d,\"icc\":%d,\"deep\":%d,\"annotKinds\":%d,\"annotColours\":%d,\"glyphSets\":%d}",
			blank, f.gstate + f.opm, f.boxes, f.inherited, f.signatures, f.widths, f.tt_encoding, f.jpx, f.groups, f.ocg, f.icc, f.deep,
			f.annot_kinds, f.annot_colours, f.glyph_sets);
		s = buffer_to_string(CTX, b);
	}
	fz_always(CTX)
	{
		pa_found_drop(CTX, &f);
		fz_drop_buffer(CTX, b);
	}
	fz_catch(CTX)
	{
		if (keep)
			abandon_step(CTX, pdf);
		FAIL();
		return NULL;
	}
	return s;
}

/* The PDF/A part and level the file's XMP claims ("2B"), or "" (none, or not a PDF). */
int fo_pdfa_claim(fo_ctx *c, fo_doc *d, char *out, int size)
{
	pdf_document *pdf = pdf_specifics(CTX, (fz_document *)d);
	char *xmp = NULL;
	out[0] = 0;
	if (!pdf)
		return 0;
	fz_var(xmp);
	fz_try(CTX)
	{
		xmp = pa_xmp(CTX, pdf);
		if (xmp)
		{
			char part[16], level[16];
			pa_xmp_value(xmp, "pdfaid:part", part, sizeof part);
			pa_xmp_value(xmp, "pdfaid:conformance", level, sizeof level);
			if (part[0])
				fz_snprintf(out, size, "%s%s", part, level);
		}
	}
	fz_always(CTX)
		fz_free(CTX, xmp);
	fz_catch(CTX)
	{
		FAIL();
		return -1;
	}
	return 0;
}
