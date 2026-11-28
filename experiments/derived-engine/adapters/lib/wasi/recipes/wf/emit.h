#ifndef FOLIO_EMIT_H
#define FOLIO_EMIT_H

#include <stddef.h>

#ifdef __wasm__
__attribute__((import_module("folio"), import_name("emit"))) extern void folio_emit(
	const void* p, size_t n
);
#else
	#include <stdio.h>
static void folio_emit(const void* p, size_t n) {
	fwrite(p, 1, n, stdout);
}
#endif

static void folio_emit_u32(unsigned v) {
	unsigned char b[4] = {
		(unsigned char) v, (unsigned char) (v >> 8), (unsigned char) (v >> 16),
		(unsigned char) (v >> 24)
	};
	folio_emit(b, 4);
}

#endif
