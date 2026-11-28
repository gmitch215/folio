#include <stdlib.h>
#include <string.h>

#include "engine.h"

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
	dm_static* s = NULL;
	dm_error err;
	memset(&err, 0, sizeof err);
	int rc = dm_static_analyze(data, size, &s, &err);
	if (!s) return 0;

	char how[256];
	dm_static_runnable(s, how, sizeof how);
	dm_static_minhash(s);
	dm_static_initial_memory(s);
	const dm_seg* segs = NULL;
	dm_static_segments(s, &segs);

	dm_buf js = {0};
	dm_static_to_json(s, &js);
	dm_buf_free(&js);

	if (rc == DM_OK) {
		dm_mem img;
		memset(&img, 0, sizeof img);
		if (dm_static_init_image(data, size, s, &img, &err) == DM_OK) {
			if (img.npages != img.size / DM_PAGE) abort();
			dm_mem_free(&img);
		}
	}
	dm_static_free(s);
	return 0;
}
