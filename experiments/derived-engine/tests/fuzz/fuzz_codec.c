#include <stdlib.h>
#include <string.h>

#include "fuzz_codec_ctx.h"

static dm_fuzz_codec_env env;
static int ready;

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	if (size < 2) return 0;
	if (!ready) {
		dm_fuzz_codec_env_init(&env);
		ready = 1;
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
