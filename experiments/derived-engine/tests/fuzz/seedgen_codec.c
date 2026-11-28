// writes one seed per predictor and variant into argv[1]: byte 0 is the predictor index, byte 1 the
// variant bits, the rest the encoding of a target page under that context

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fuzz_codec_ctx.h"

int main(int argc, char** argv) {
	if (argc != 2) return 2;
	static dm_fuzz_codec_env env;
	dm_fuzz_codec_env_init(&env);
	uint8_t target[DM_PAGE];
	for (int i = 0; i < DM_PAGE; i++) target[i] = (uint8_t) (env.left[i] ^ (i % 17 ? 0 : 0x5a));
	int written = 0;
	for (int p = 0; p < DM_FUZZ_NPREDS; p++) {
		for (int v = 0; v < 16; v++) {
			uint32_t page = DM_FUZZ_PAGES[(v >> 2) & 3];
			dm_codec_ctx c = dm_fuzz_codec_ctx(&env, v & 1, (v >> 1) & 1, page);
			dm_buf out = {0};
			if (dm_codec_encode(DM_FUZZ_PREDS[p], target, &c, &out) != DM_OK) {
				dm_buf_free(&out);
				continue;
			}
			char path[512];
			snprintf(path, sizeof path, "%s/p%02d-v%02d.bin", argv[1], p, v);
			FILE* f = fopen(path, "wb");
			if (!f) return 1;
			uint8_t hdr[2] = {(uint8_t) p, (uint8_t) v};
			fwrite(hdr, 1, 2, f);
			fwrite(out.p, 1, out.n, f);
			fclose(f);
			dm_buf_free(&out);
			written++;
		}
	}
	printf("%d seeds\n", written);
	return 0;
}
