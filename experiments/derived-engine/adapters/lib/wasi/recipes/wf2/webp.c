// libwebp target: decodes a still WebP to RGBA; emits the size and a 64-bit fnv-1a of the pixels,
// or 0xfffffffe on failure
#include "fnv.h"
#include "webp/decode.h"
#include <stddef.h>
#include <stdint.h>

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
	int w = 0, h = 0;
	uint8_t* rgba = WebPDecodeRGBA(data, size, &w, &h);
	if (!rgba) {
		folio_emit_u32(0xfffffffeu);
		return 0;
	}
	folio_emit_u32((unsigned) w);
	folio_emit_u32((unsigned) h);
	emit_fnv(rgba, (size_t) w * (size_t) h * 4);
	WebPFree(rgba);
	return 0;
}
