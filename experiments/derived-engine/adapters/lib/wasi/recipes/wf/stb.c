// stb_image target: decode 8-bit with the file's own channel count; emits the size, channels and a
// fnv-1a hash of the pixels, or the failure reason
#define STB_IMAGE_IMPLEMENTATION
#include "emit.h"
#include "stb_image.h"
#include <stdint.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
	int w = 0, h = 0, c = 0;
	unsigned char* px = stbi_load_from_memory(data, (int) size, &w, &h, &c, 0);
	if (!px) {
		const char* why = stbi_failure_reason();
		size_t n = strlen(why);
		folio_emit_u32(0xffffffffu);
		folio_emit_u32((unsigned) n);
		folio_emit(why, n);
		return 0;
	}
	uint64_t hash = 1469598103934665603ull;
	size_t n = (size_t) w * (size_t) h * (size_t) c;
	for (size_t i = 0; i < n; i++) {
		hash ^= px[i];
		hash *= 1099511628211ull;
	}
	folio_emit_u32((unsigned) w);
	folio_emit_u32((unsigned) h);
	folio_emit_u32((unsigned) c);
	folio_emit_u32((unsigned) hash);
	folio_emit_u32((unsigned) (hash >> 32));
	stbi_image_free(px);
	return 0;
}
