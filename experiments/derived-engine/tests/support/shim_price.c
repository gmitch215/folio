// test-only stand-ins for util.c (dm_buf_*, dm_mem_*) and the static parser's segment accessor
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
	char tmp[512];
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

size_t dm_static_segments(const dm_static* s, const dm_seg** segs) {
	(void) s;
	*segs = NULL;
	return 0;
}
