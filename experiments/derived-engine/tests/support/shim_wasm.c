#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"

// test-only stand-ins for util.c; same signatures

int dm_buf_put(dm_buf* b, const void* p, size_t n) {
	if (b->n + n > b->cap) {
		size_t nc = b->cap ? b->cap : 4096;
		while (nc < b->n + n) nc *= 2;
		uint8_t* q = realloc(b->p, nc);
		if (!q) return DM_ENOMEM;
		b->p = q;
		b->cap = nc;
	}
	memcpy(b->p + b->n, p, n);
	b->n += n;
	return DM_OK;
}

int dm_buf_printf(dm_buf* b, const char* fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	if (n < 0) return DM_EIO;
	char* tmp = malloc((size_t) n + 1);
	if (!tmp) return DM_ENOMEM;
	va_start(ap, fmt);
	vsnprintf(tmp, (size_t) n + 1, fmt, ap);
	va_end(ap);
	int rc = dm_buf_put(b, tmp, (size_t) n);
	free(tmp);
	return rc;
}

void dm_buf_free(dm_buf* b) {
	free(b->p);
	memset(b, 0, sizeof *b);
}

int dm_mem_init(dm_mem* m, uint64_t size) {
	m->size = size;
	m->npages = (uint32_t) (size / DM_PAGE);
	m->pages = calloc(m->npages ? m->npages : 1, sizeof *m->pages);
	m->pool = NULL;
	return m->pages ? DM_OK : DM_ENOMEM;
}

uint8_t* dm_mem_page_rw(dm_mem* m, uint32_t page) {
	if (page >= m->npages) return NULL;
	if (!m->pages[page]) m->pages[page] = calloc(1, DM_PAGE);
	return m->pages[page];
}

const uint8_t* dm_mem_page(const dm_mem* m, uint32_t page) {
	return page < m->npages ? m->pages[page] : NULL;
}

void dm_mem_free(dm_mem* m) {
	for (uint32_t i = 0; i < m->npages; i++) free(m->pages[i]);
	free(m->pages);
	memset(m, 0, sizeof *m);
}
