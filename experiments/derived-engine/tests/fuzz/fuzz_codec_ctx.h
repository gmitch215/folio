#ifndef DM_FUZZ_CODEC_CTX_H
#define DM_FUZZ_CODEC_CTX_H

#include <stdint.h>
#include <string.h>

#include "engine.h"

// shared by the codec harness and the seed generator: one fixed context, chosen per input by
// two header bytes (predictor index, then variant bits: 0 cur_mem, 1 live mask, 2-3 page choice)
static const int DM_FUZZ_PREDS[] = {DM_P_ZERO,    DM_P_CONST, DM_P_MODULE, DM_P_TEMPORAL,
									DM_P_TDELTA,  DM_P_MATCH, DM_P_LUT,    DM_P_STRIDE1,
									DM_P_STRIDEC, DM_P_UP,    DM_P_MED,    DM_P_W32,
									DM_P_W64,     DM_P_RAW};
#define DM_FUZZ_NPREDS ((int) (sizeof DM_FUZZ_PREDS / sizeof DM_FUZZ_PREDS[0]))

static const uint32_t DM_FUZZ_PAGES[4] = {0, 5, 8, 17};

typedef struct {
	uint8_t left[DM_PAGE], parent[DM_PAGE], module[DM_PAGE], live[DM_PAGE], lut[8 * 256];
	dm_mem cur, parent_mem;
} dm_fuzz_codec_env;

static inline void dm_fuzz_codec_env_init(dm_fuzz_codec_env* e) {
	uint64_t rs = 0x2545F4914F6CDD1Dull;
	for (int i = 0; i < DM_PAGE; i++) {
		rs ^= rs << 13, rs ^= rs >> 7, rs ^= rs << 17;
		e->left[i] = (uint8_t) (i * 3 + (i >> 8));
		e->parent[i] = (uint8_t) (e->left[i] + (rs & 3));
		e->module[i] = i % 97 ? 0 : (uint8_t) (rs >> 40);
		e->live[i] = (i % 5) != 4;
	}
	for (int i = 0; i < 8 * 256; i++) e->lut[i] = (uint8_t) (i * 7 + (i >> 8) * 13);
	dm_mem_init(&e->cur, 32 * (uint64_t) DM_PAGE);
	dm_mem_init(&e->parent_mem, 16 * (uint64_t) DM_PAGE);
	for (uint32_t p = 0; p < 32; p++) {
		uint8_t* pg = dm_mem_page_rw(&e->cur, p);
		for (int i = 0; i < DM_PAGE; i++) pg[i] = (uint8_t) (p * 31 + i * 5 + (i >> 7));
	}
	for (uint32_t p = 0; p < 16; p++) {
		uint8_t* pg = dm_mem_page_rw(&e->parent_mem, p);
		for (int i = 0; i < DM_PAGE; i++) pg[i] = (uint8_t) (p * 17 + i * 3 + (i >> 9));
	}
}

static inline dm_codec_ctx dm_fuzz_codec_ctx(
	const dm_fuzz_codec_env* e, int use_cur, int use_live, uint32_t page
) {
	dm_codec_ctx c;
	memset(&c, 0, sizeof c);
	c.left = e->left;
	c.parent = e->parent;
	c.module = e->module;
	c.live = use_live ? e->live : NULL;
	c.lag_c = 3;
	c.lag_s = 1152;
	c.lut = e->lut;
	c.match_off = 0;
	c.parent_mem = &e->parent_mem;
	c.page = page;
	c.cur_mem = use_cur ? &e->cur : NULL;
	return c;
}

#endif
