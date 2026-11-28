#ifndef FOLIO_WF2_FNV_H
#define FOLIO_WF2_FNV_H

#include "emit.h"
#include <stddef.h>
#include <stdint.h>

static uint64_t fnv64(const void* p, size_t n) {
	const unsigned char* b = (const unsigned char*) p;
	uint64_t h = 1469598103934665603ull;
	for (size_t i = 0; i < n; i++) {
		h ^= b[i];
		h *= 1099511628211ull;
	}
	return h;
}

static void emit_fnv(const void* p, size_t n) {
	uint64_t h = fnv64(p, n);
	folio_emit(&h, 8);
}

#endif
