// test-only stand-ins for util.c (dm_buf_*, dm_mem_*) until the core lane lands.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/core/engine.h"

int dm_buf_put(dm_buf* b, const void* p, size_t n) {
	if (n > SIZE_MAX - b->n) return DM_ENOMEM;
	if (b->n + n > b->cap) {
		size_t cap = b->cap ? b->cap : 256;
		while (cap < b->n + n) cap *= 2;
		uint8_t* q = realloc(b->p, cap);
		if (!q) return DM_ENOMEM;
		b->p = q;
		b->cap = cap;
	}
	memcpy(b->p + b->n, p, n);
	b->n += n;
	return DM_OK;
}

int dm_buf_printf(dm_buf* b, const char* fmt, ...) {
	char tmp[1024];
	va_list ap;
	va_start(ap, fmt);
	int k = vsnprintf(tmp, sizeof tmp, fmt, ap);
	va_end(ap);
	if (k < 0) return DM_EIO;
	if ((size_t) k < sizeof tmp) return dm_buf_put(b, tmp, (size_t) k);
	char* big = malloc((size_t) k + 1);
	if (!big) return DM_ENOMEM;
	va_start(ap, fmt);
	vsnprintf(big, (size_t) k + 1, fmt, ap);
	va_end(ap);
	int rc = dm_buf_put(b, big, (size_t) k);
	free(big);
	return rc;
}

void dm_buf_free(dm_buf* b) {
	free(b->p);
	b->p = NULL;
	b->n = b->cap = 0;
}

int dm_mem_init(dm_mem* m, uint64_t size) {
	if (size % DM_PAGE || size / DM_PAGE > UINT32_MAX) return DM_EINVAL;
	m->pages = calloc((size_t) (size / DM_PAGE), sizeof *m->pages);
	if (!m->pages && size) return DM_ENOMEM;
	m->size = size;
	m->npages = (uint32_t) (size / DM_PAGE);
	m->pool = NULL;
	return DM_OK;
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
	if (m->pages)
		for (uint32_t i = 0; i < m->npages; i++) free(m->pages[i]);
	free(m->pages);
	memset(m, 0, sizeof *m);
}
