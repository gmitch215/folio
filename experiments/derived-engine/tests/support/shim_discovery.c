// test-only stand-ins for the util.c, safeio.c, log.c and db.c symbols the discovery code uses
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "engine.h"

int dm_buf_put(dm_buf* b, const void* p, size_t n) {
	if (b->n + n > b->cap) {
		size_t nc = b->cap ? b->cap : 4096;
		while (nc < b->n + n) nc *= 2;
		uint8_t* np = realloc(b->p, nc);
		if (!np) return DM_ENOMEM;
		b->p = np;
		b->cap = nc;
	}
	if (n) memcpy(b->p + b->n, p, n);
	b->n += n;
	return DM_OK;
}

int dm_buf_printf(dm_buf* b, const char* fmt, ...) {
	char tmp[2048];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
	va_end(ap);
	if (n < 0) return DM_EIO;
	return dm_buf_put(b, tmp, (size_t) n < sizeof tmp ? (size_t) n : sizeof tmp - 1);
}

void dm_buf_free(dm_buf* b) {
	free(b->p);
	b->p = NULL;
	b->n = b->cap = 0;
}

int dm_mem_init(dm_mem* m, uint64_t size) {
	m->size = size;
	m->npages = (uint32_t) (size / DM_PAGE);
	m->pages = calloc(m->npages ? m->npages : 1, sizeof *m->pages);
	m->pool = NULL;
	return m->pages ? DM_OK : DM_ENOMEM;
}

uint8_t* dm_mem_page_rw(dm_mem* m, uint32_t page) {
	if (!m->pages[page]) m->pages[page] = calloc(1, DM_PAGE);
	return m->pages[page];
}

const uint8_t* dm_mem_page(const dm_mem* m, uint32_t page) {
	return page < m->npages ? m->pages[page] : NULL;
}

void dm_mem_free(dm_mem* m) {
	for (uint32_t p = 0; p < m->npages; p++) free(m->pages[p]);
	free(m->pages);
	m->pages = NULL;
	m->npages = 0;
	m->size = 0;
}

int dm_err_set(dm_error* e, int code, const char* fmt, ...) {
	if (e) {
		e->code = code;
		va_list ap;
		va_start(ap, fmt);
		vsnprintf(e->msg, sizeof e->msg, fmt, ap);
		va_end(ap);
	}
	return code;
}

int dm_mkdir_p(const char* path, dm_error* err) {
	char b[1024];
	snprintf(b, sizeof b, "%s", path);
	for (char* p = b + 1; *p; p++) {
		if (*p != '/') continue;
		*p = 0;
		mkdir(b, 0755);
		*p = '/';
	}
	if (mkdir(b, 0755) != 0 && access(b, F_OK) != 0) return dm_err_set(err, DM_EIO, "mkdir %s", b);
	return DM_OK;
}

int dm_write_file(const char* path, const void* p, size_t n, dm_error* err) {
	char tmp[1100];
	snprintf(tmp, sizeof tmp, "%s.tmp.%d", path, (int) getpid());
	FILE* f = fopen(tmp, "wb");
	if (!f) return dm_err_set(err, DM_EIO, "open %s", tmp);
	size_t w = n ? fwrite(p, 1, n, f) : 0;
	fclose(f);
	if (w != n || rename(tmp, path) != 0) return dm_err_set(err, DM_EIO, "write %s", path);
	return DM_OK;
}

void dm_logf(const char* name, int level, const char* fmt, ...) {
	(void) name, (void) level, (void) fmt;
}

int dm_path(char* out, size_t n, const char* rel) {
	const char* root = getenv("DM_DISC_ROOT");
	if (!root) root = "/tmp/dm-disc-root";
	int r = snprintf(out, n, "%s/%s", root, rel);
	return r < 0 || (size_t) r >= n ? DM_EINVAL : DM_OK;
}

int dm_db_open(const char* path, void** out, dm_error* err) {
	(void) path;
	*out = NULL;
	return dm_err_set(err, DM_ENOTSUP, "no db in the shim build");
}

int dm_db_run(void* db, const char* sql, const char* fmt, ...) {
	(void) db, (void) sql, (void) fmt;
	return DM_ENOTSUP;
}

void dm_db_close(void* db) {
	(void) db;
}
