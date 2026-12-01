#include <stdlib.h>
#include <string.h>

#include "codec2.h"
#include "fuzz_codec_ctx.h"

static dm_fuzz_codec_env env;
static int ready;
static ZSTD_DCtx* zd;
static const uint8_t V2_IDS[4] = {DM2_XR, DM2_WR, DM2_ZREF, DM2_SHUF};
static uint8_t space[4 * DM_PAGE];

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
	if (size < 2) return 0;
	if (!ready) {
		dm_fuzz_codec_env_init(&env);
		for (size_t i = 0; i < sizeof space; i++) space[i] = (uint8_t) (i * 31 + (i >> 9));
		zd = ZSTD_createDCtx();
		ready = 1;
	}
	if (data[0] & 0x80) {
		// v2 members: the first byte picks the member, the rest is the frame body
		uint8_t frame[8192], page[DM_PAGE];
		size_t n = size - 1;
		if (n > sizeof frame) return 0;
		memcpy(frame, data + 1, n);
		frame[0] = (data[0] & 0x10) ? DM2_DM : V2_IDS[data[0] & 3];
		dm2_ctx c = {
			(data[0] & 4) ? env.module : NULL, (data[0] & 8) ? env.parent : NULL, NULL, zd
		};
		// a displaced-match frame also reads a space larger than the page, with the page inside it
		if (data[0] & 0x20) c.space[0] = (dm2_space){space, sizeof space, 2 * DM_PAGE};
		(void) dm2_decode(frame, n, &c, page);
		return 0;
	}
	int pred = DM_FUZZ_PREDS[data[0] % DM_FUZZ_NPREDS];
	int variant = data[1];
	int use_live = (variant >> 1) & 1;
	uint32_t index = DM_FUZZ_PAGES[(variant >> 2) & 3];
	dm_codec_ctx c = dm_fuzz_codec_ctx(&env, variant & 1, use_live, index);
	uint8_t page[DM_PAGE];
	if (dm_codec_decode(pred, data + 2, size - 2, &c, page) != DM_OK) return 0;
	if (use_live) {
		for (int i = 0; i < DM_PAGE; i++) {
			if (!env.live[i] && page[i]) abort();
		}
	}
	return 0;
}
