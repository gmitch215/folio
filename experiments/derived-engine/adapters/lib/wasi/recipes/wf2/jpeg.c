// libjpeg-turbo target: TurboJPEG header and RGB decode; emits size, subsampling, colourspace and a
// 64-bit fnv-1a of the pixels
#include "fnv.h"
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <turbojpeg.h>

#define MAX_PIXELS (1u << 22)

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
	tjhandle th = tjInitDecompress();
	int w = 0, h = 0, sub = 0, cs = 0;
	if (!th || tjDecompressHeader3(th, data, size, &w, &h, &sub, &cs) != 0 || w <= 0 || h <= 0 ||
		(uint64_t) w * (uint64_t) h > MAX_PIXELS) {
		folio_emit_u32(0xfffffffeu);
		tjDestroy(th);
		return 0;
	}
	unsigned char* buf = malloc((size_t) w * h * 3);
	if (!buf) {
		folio_emit_u32(0xfffffffdu);
		tjDestroy(th);
		return 0;
	}
	int rc = tjDecompress2(th, data, size, buf, w, 0, h, TJPF_RGB, 0);
	folio_emit_u32((unsigned) rc);
	folio_emit_u32((unsigned) w);
	folio_emit_u32((unsigned) h);
	folio_emit_u32((unsigned) sub);
	folio_emit_u32((unsigned) cs);
	if (rc == 0) emit_fnv(buf, (size_t) w * h * 3);
	free(buf);
	tjDestroy(th);
	return 0;
}
