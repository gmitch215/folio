#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"

static uint64_t rs = 0x9E3779B97F4A7C15ull;

static uint32_t rnd(void) {
	rs ^= rs << 13;
	rs ^= rs >> 7;
	rs ^= rs << 17;
	return (uint32_t) (rs >> 11);
}

static const int PREDS[] = {DM_P_ZERO,  DM_P_CONST, DM_P_MODULE,  DM_P_TEMPORAL, DM_P_TDELTA,
							DM_P_MATCH, DM_P_LUT,   DM_P_STRIDE1, DM_P_STRIDEC,  DM_P_UP,
							DM_P_MED,   DM_P_W32,   DM_P_W64,     DM_P_ZSTD1,    DM_P_RAW};
#define NPREDS ((int) (sizeof PREDS / sizeof PREDS[0]))

// structured content: ramp, image rows (stride 1152), struct array (stride 24), pointers, text,
// zero, constant, noise
static void gen_page(uint8_t* p, int kind) {
	switch (kind) {
		case 0:
			for (int i = 0; i < DM_PAGE; i++) p[i] = (uint8_t) (i * 3 + (i >> 8));
			break;
		case 1:
			for (int i = 0; i < DM_PAGE; i++) {
				int row = i / 1152, col = i % 1152;
				p[i] = (uint8_t) (row * 7 + col / 3 + (rnd() & 1));
			}
			break;
		case 2:
			for (int i = 0; i < DM_PAGE; i++) {
				int f = i % 24;
				p[i] = f < 4   ? (uint8_t) ((i / 24) >> (8 * f))
					   : f < 8 ? (uint8_t) (rnd() & 3)
							   : 0x41;
			}
			break;
		case 3:
			for (int i = 0; i + 4 <= DM_PAGE; i += 4) {
				uint32_t v = 0x10000000u + (uint32_t) (i / 4) * 40u;
				memcpy(p + i, &v, 4);
			}
			break;
		case 4:
			for (int i = 0; i < DM_PAGE; i++) p[i] = (uint8_t) "the quick brown fox "[i % 20];
			break;
		case 5: memset(p, 0, DM_PAGE); break;
		case 6: memset(p, (int) (rnd() & 0xff), DM_PAGE); break;
		default:
			for (int i = 0; i < DM_PAGE; i++) p[i] = (uint8_t) rnd();
	}
}

static void rand_page(uint8_t* p) {
	for (int i = 0; i < DM_PAGE; i++) p[i] = (uint8_t) rnd();
}

static void make_live(uint8_t* live) {
	memset(live, 1, DM_PAGE);
	if (rnd() % 3) return;
	int a = (int) (rnd() % DM_PAGE), n = (int) (rnd() % 512);
	for (int i = a; i < a + n && i < DM_PAGE; i++) live[i] = 0;
}

static void view_of(const uint8_t* p, const uint8_t* live, uint8_t* v) {
	for (int i = 0; i < DM_PAGE; i++) v[i] = live[i] ? p[i] : 0;
}

// a memory of views (dead bytes zero), as the pricing code hands to cur_mem
static void fill_views(dm_mem* m) {
	uint8_t* live = malloc(DM_PAGE);
	for (uint32_t p = 0; p < m->npages; p++) {
		uint8_t* w = dm_mem_page_rw(m, p);
		rand_page(w);
		make_live(live);
		for (int i = 0; i < DM_PAGE; i++) {
			if (!live[i]) w[i] = 0;
		}
	}
	free(live);
}

int dm_codec_internal_reference_cost(int pred, const uint8_t* page, const dm_codec_ctx* c);
void dm_codec_internal_cost_all(
	const uint8_t* page, const dm_codec_ctx* base, const dm_codec_ctx* lut,
	const dm_codec_ctx* match, uint16_t cost[DM_NPRED]
);
void dm_codec_internal_set_seam(unsigned bits);
void dm_codec_internal_set_block_start(int64_t lo);
void dm_codec_internal_set_real_view(int on);

static int checks = 0, failures = 0;

#define CHECK(cond, ...)                                                                           \
	do {                                                                                           \
		checks++;                                                                                  \
		if (!(cond)) {                                                                             \
			failures++;                                                                            \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                   \
			fprintf(stderr, __VA_ARGS__);                                                          \
			fputc('\n', stderr);                                                                   \
		}                                                                                          \
	} while (0)

// one page: cost == encoded length, decode == page on live bytes, dead bytes decode to 0
static void round_trip(
	const uint8_t* page, const uint8_t* live, const uint8_t* left, const uint8_t* parent,
	const uint8_t* module, const uint8_t* lut, int lag_c, int lag_s, const dm_mem* pmem,
	int32_t match_off, uint32_t pg_index, const dm_mem* cmem, int* counts
) {
	dm_codec_ctx c = {0};
	c.left = left;
	c.cur_mem = cmem;
	c.parent = parent;
	c.module = module;
	c.live = live;
	c.lag_c = (uint16_t) lag_c;
	c.lag_s = (uint16_t) lag_s;
	c.lut = lut;
	c.match_off = match_off;
	c.parent_mem = pmem;
	c.page = pg_index;
	for (int q = 0; q < NPREDS; q++) {
		int pred = PREDS[q];
		int cost = dm_codec_cost(pred, page, &c);
		int ref = dm_codec_internal_reference_cost(pred, page, &c);
		CHECK(
			cost == ref || (cost >= DM_PAGE + 4 && ref >= DM_PAGE + 4),
			"pred %d cost %d, reference %d", pred, cost, ref
		);
		dm_buf out = {0};
		int rc = dm_codec_encode(pred, page, &c, &out);
		if (cost >= DM_PAGE + 4 && pred != DM_P_RAW && rc != DM_OK) {
			CHECK(rc == DM_ENOTSUP, "pred %d unavailable but encode returned %d", pred, rc);
			dm_buf_free(&out);
			continue;
		}
		CHECK(rc == DM_OK, "pred %d encode rc %d", pred, rc);
		if (rc) {
			dm_buf_free(&out);
			continue;
		}
		CHECK((int) out.n == cost, "pred %d cost %d != encoded %zu", pred, cost, out.n);
		uint8_t dec[DM_PAGE];
		int dr = dm_codec_decode(pred, out.p, out.n, &c, dec);
		CHECK(dr == DM_OK, "pred %d decode rc %d", pred, dr);
		int same = 1;
		for (int i = 0; i < DM_PAGE; i++) {
			uint8_t want = live[i] ? page[i] : 0;
			if (dec[i] != want) {
				same = 0;
				break;
			}
		}
		CHECK(same, "pred %d round trip mismatch", pred);
		counts[q]++;
		dm_buf_free(&out);
	}
}

// v5 tier table, written out here so the test does not reuse the code under test
static int v5_tier(int k) {
	static const int cap[] = {0, 4, 9, 20, 41, 84, 169, 254, 472, 984, 1496, 2008, 2520, 3032};
	static const int size[] = {0,   16,   32,   64,   128,  256,  512,
							   768, 1024, 1536, 2048, 2560, 3072, 3584};
	if (k == 0) return 0;
	for (int t = 1; t < 14; t++) {
		if (k <= cap[t]) return size[t];
	}
	return 4096;
}

// exceptions on both sides of the sparse/bitmap boundary (340 / 341) and the bitmap cap (3032)
static void bitmap_tiers(void) {
	static const int ks[] = {1, 340, 341, 472, 473, 984, 985, 3032};
	uint8_t *parent = malloc(DM_PAGE), *page = malloc(DM_PAGE), *live = malloc(DM_PAGE);
	uint8_t dec[DM_PAGE];
	for (size_t q = 0; q < sizeof ks / sizeof ks[0]; q++) {
		int k = ks[q];
		rand_page(parent);
		memcpy(page, parent, DM_PAGE);
		memset(live, 1, DM_PAGE);
		for (int j = 0; j < k; j++) {
			int pos = (int) ((long) j * DM_PAGE / k);
			page[pos] = (uint8_t) (parent[pos] ^ 0x5a);
		}
		dm_codec_ctx c = {0};
		c.parent = parent;
		c.live = live;
		int cost = dm_codec_cost(DM_P_TEMPORAL, page, &c);
		CHECK(
			cost == v5_tier(k) + 4, "k=%d temporal cost %d, v5 charges %d", k, cost, v5_tier(k) + 4
		);
		dm_buf out = {0};
		int rc = dm_codec_encode(DM_P_TEMPORAL, page, &c, &out);
		CHECK(rc == DM_OK && (int) out.n == cost, "k=%d encode rc %d length %zu", k, rc, out.n);
		if (rc == DM_OK) {
			CHECK(
				dm_codec_decode(DM_P_TEMPORAL, out.p, out.n, &c, dec) == DM_OK,
				"k=%d decode failed", k
			);
			CHECK(memcmp(dec, page, DM_PAGE) == 0, "k=%d bitmap round trip mismatch", k);
		}
		dm_buf_free(&out);
	}
	free(parent);
	free(page);
	free(live);
}

static void fuzz_decode(void) {
	uint8_t live[DM_PAGE];
	memset(live, 1, sizeof live);
	uint8_t page[DM_PAGE], buf[DM_PAGE];
	rand_page(page);
	dm_codec_ctx c = {0};
	c.live = live;
	c.lag_c = 3;
	c.lag_s = 1152;
	c.left = page;
	for (int it = 0; it < 300; it++) {
		size_t n = rnd() % 6000;
		uint8_t* enc = malloc(n ? n : 1);
		for (size_t i = 0; i < n; i++) enc[i] = (uint8_t) rnd();
		for (int q = 0; q < NPREDS; q++) {
			int rc = dm_codec_decode(PREDS[q], enc, n, &c, buf);
			(void) rc;
		}
		free(enc);
	}
	// a valid stream cut short or padded must be refused, not read past its end
	dm_buf out = {0};
	dm_codec_encode(DM_P_STRIDE1, page, &c, &out);
	CHECK(out.n > 3, "stride1 encoding too short for the truncation test");
	CHECK(dm_codec_decode(DM_P_STRIDE1, out.p, out.n - 1, &c, buf) != DM_OK, "truncated accepted");
	dm_buf_free(&out);
}

// up at lag 8192 reads two pages back through cur_mem; a keyframe group never reads before itself
static void cross_page(void) {
	dm_mem m;
	dm_mem_init(&m, 16 * DM_PAGE);
	fill_views(&m);
	uint8_t *page = malloc(DM_PAGE), *live = malloc(DM_PAGE), *dec = malloc(DM_PAGE);
	memset(live, 1, DM_PAGE);
	memcpy(page, dm_mem_page(&m, 8), DM_PAGE);
	dm_codec_ctx c = {0};
	c.live = live;
	c.lag_s = 8192;
	c.page = 10;
	int none = dm_codec_cost(DM_P_UP, page, &c);
	c.cur_mem = &m;
	int with = dm_codec_cost(DM_P_UP, page, &c);
	CHECK(
		with <= DM_PAGE / 8 + 2 && with < none, "up lag 8192 with cur_mem costs %d, without %d",
		with, none
	);
	dm_buf out = {0};
	CHECK(
		dm_codec_encode(DM_P_UP, page, &c, &out) == DM_OK && (int) out.n == with,
		"up lag 8192 encode"
	);
	CHECK(
		dm_codec_decode(DM_P_UP, out.p, out.n, &c, dec) == DM_OK && memcmp(dec, page, DM_PAGE) == 0,
		"up lag 8192 round trip"
	);
	dm_buf_free(&out);

	rand_page(page);
	c.page = 8;
	c.lag_s = 4096;
	int key_with = dm_codec_cost(DM_P_UP, page, &c);
	c.cur_mem = NULL;
	int key_none = dm_codec_cost(DM_P_UP, page, &c);
	CHECK(key_with == key_none, "keyframe 8 up read page 7: %d vs %d", key_with, key_none);

	c.page = 10;
	c.lag_s = 12288;
	c.cur_mem = &m;
	int out_group = dm_codec_cost(DM_P_UP, page, &c);
	c.cur_mem = NULL;
	CHECK(out_group == dm_codec_cost(DM_P_UP, page, &c), "page 10 up read page 7 across the group");

	free(page);
	free(live);
	free(dec);
	dm_mem_free(&m);
}

// words drawn from magnitude mixtures, so the rice parameter search sees escapes and ties
static void gen_words(uint8_t* p, int mode) {
	uint64_t acc = ((uint64_t) rnd() << 32) | rnd();
	for (int i = 0; i + 8 <= DM_PAGE; i += 8) {
		uint64_t step;
		switch (mode) {
			case 0: step = rnd() % 4; break;
			case 1: step = (uint64_t) 1 << (rnd() % 40); break;
			case 2: step = rnd() % 3 ? rnd() % 16 : ((uint64_t) rnd() << 32 | rnd()); break;
			case 3: step = (uint64_t) (rnd() % 1000) * 4096; break;
			default: step = rnd() % 3 ? 0 : (uint64_t) (int64_t) ((int) (rnd() % 200) - 100);
		}
		acc += rnd() & 1 ? step : (uint64_t) 0 - step;
		if (mode == 2 && rnd() % 9 == 0) acc ^= (uint64_t) rnd() << (rnd() % 33);
		memcpy(p + i, &acc, 8);
	}
}

// every cost path against the per-byte reference, across the seam combinations
static void parity(void) {
	static const int lags[] = {0, 48, 1152, 4096, 8192, 12288, 65536};
	dm_mem cm, pm;
	dm_mem_init(&cm, 16 * DM_PAGE);
	fill_views(&cm);
	dm_mem_init(&pm, 4 * DM_PAGE);
	for (uint32_t p = 0; p < pm.npages; p++) {
		uint8_t* w = dm_mem_page_rw(&pm, p);
		for (int i = 0; i < DM_PAGE; i++) w[i] = (uint8_t) (rnd() % 7 ? 0 : rnd());
	}
	uint8_t page[DM_PAGE], parent[DM_PAGE], module[DM_PAGE], left[DM_PAGE], live[DM_PAGE];
	uint8_t lut[8 * 256];
	int finite[NPREDS] = {0};
	for (int n = 0; n < 900; n++) {
		if (n % 3 == 0)
			gen_words(page, n % 5);
		else if (n % 3 == 1)
			gen_page(page, n % 8);
		else
			rand_page(page);
		if (n % 19 == 0) memset(page, 0, DM_PAGE);
		make_live(live);
		if (n % 11 == 0) {
			for (int i = 0; i < DM_PAGE; i++) live[i] = (uint8_t) (rnd() % 5 != 0);
		}
		if (n % 13 == 0) memset(live, 0, DM_PAGE);
		for (int i = 0; i < DM_PAGE; i++) {
			parent[i] = n % 4 ? page[i] ^ (uint8_t) (rnd() % 9 == 0 ? rnd() : 0) : (uint8_t) rnd();
			module[i] = n % 5 ? page[i] : (uint8_t) rnd();
			left[i] = live[i] ? (uint8_t) rnd() : 0;
		}
		for (int i = 0; i < 8 * 256; i++) lut[i] = (uint8_t) (n % 6 ? i : rnd());
		unsigned seam = (unsigned) (rnd() % 8);
		dm_codec_internal_set_seam(seam);
		dm_codec_internal_set_real_view(n % 7 == 0);
		uint32_t pg = rnd() % 20;
		int32_t moff = n % 6 == 0 ? INT32_MIN : (int32_t) (rnd() % 20000) - 6000;
		if (n % 23 == 0) {
			pg = 0;
			moff = 16;
			for (int i = 0; i < DM_PAGE; i++) {
				uint32_t a = 16u + (uint32_t) i;
				page[i] = dm_mem_page(&pm, a / DM_PAGE)[a % DM_PAGE];
			}
		}
		dm_codec_internal_set_block_start(
			(int64_t) pg * DM_PAGE + (int64_t) (rnd() % 12288) - 8192
		);
		dm_codec_ctx c = {0};
		c.left = n % 4 == 0 ? NULL : left;
		c.cur_mem = n % 3 ? &cm : NULL;
		c.parent = n % 9 == 0 ? NULL : parent;
		c.module = n % 10 == 0 ? NULL : module;
		c.live = n % 17 == 0 ? NULL : live;
		c.lag_c = (uint16_t) (1 + rnd() % 8);
		c.lag_s = (uint16_t) lags[rnd() % 7];
		c.lut = n % 8 == 0 ? NULL : lut;
		c.match_off = moff;
		c.parent_mem = &pm;
		c.page = pg;
		dm_codec_ctx cl = c, ck = c;
		cl.lag_c = (uint16_t) (1 + rnd() % 9);
		uint16_t all[DM_NPRED];
		dm_codec_internal_cost_all(page, &c, &cl, &ck, all);
		for (int q = 0; q < NPREDS; q++) {
			int pred = PREDS[q];
			const dm_codec_ctx* pc = pred == DM_P_LUT ? &cl : &c;
			int ref = dm_codec_internal_reference_cost(pred, page, pc);
			int one = dm_codec_cost(pred, page, pc);
			finite[q] += ref < DM_PAGE + 4;
			CHECK(
				one == ref, "n=%d seam=%u pred %d cost %d, reference %d", n, seam, pred, one, ref
			);
			if (pred != DM_P_RAW) {
				int want = ref > DM_PAGE + 4 ? DM_PAGE + 4 : ref;
				CHECK(
					all[pred] == want, "n=%d seam=%u pred %d cost_all %d, reference %d", n, seam,
					pred, all[pred], ref
				);
			}
		}
	}
	for (int q = 0; q < NPREDS; q++) {
		CHECK(
			PREDS[q] == DM_P_RAW || finite[q] >= 40, "pred %d priced on only %d of 900 pages",
			PREDS[q], finite[q]
		);
	}
	dm_codec_internal_set_seam(6);
	dm_codec_internal_set_real_view(0);
	dm_codec_internal_set_block_start(0);
	dm_mem_free(&cm);
	dm_mem_free(&pm);
}

int main(void) {
	int counts[NPREDS];
	memset(counts, 0, sizeof counts);
	uint8_t *left = malloc(DM_PAGE), *parent = malloc(DM_PAGE), *module = malloc(DM_PAGE);
	uint8_t *page = malloc(DM_PAGE), *live = malloc(DM_PAGE), *view = malloc(DM_PAGE);
	uint8_t* lut = malloc(3 * 256);
	dm_mem pm;
	dm_mem_init(&pm, 4 * DM_PAGE);
	for (uint32_t p = 0; p < pm.npages; p++) {
		uint8_t* w = dm_mem_page_rw(&pm, p);
		for (int i = 0; i < DM_PAGE; i++) w[i] = (uint8_t) rnd();
	}
	dm_mem cm;
	dm_mem_init(&cm, 16 * DM_PAGE);
	fill_views(&cm);
	for (int n = 0; n < 400; n++) {
		int structured = n >= 200;
		int match_case = n % 7 == 1;
		if (structured)
			gen_page(page, (n - 200) % 8);
		else
			rand_page(page);
		if (match_case) {
			// a copy of the parent memory at offset 16: the match predictor is feasible here
			for (int i = 0; i < DM_PAGE; i++) {
				uint32_t a = 16u + (uint32_t) i;
				page[i] = dm_mem_page(&pm, a / DM_PAGE)[a % DM_PAGE];
			}
		}
		make_live(live);
		rand_page(left);
		rand_page(module);
		for (int i = 0; i < DM_PAGE; i++) {
			parent[i] = n % 3 == 0 ? page[i] : (uint8_t) rnd();
		}
		for (int i = 0; i < 3 * 256; i++) lut[i] = (uint8_t) (rnd() & 0xff);
		if (n % 5 == 2 && !match_case) {
			// a page the transfer table explains exactly, so the lut predictor is feasible
			uint32_t pg = (uint32_t) (n % 16);
			for (int i = 0; i < DM_PAGE; i++) {
				uint32_t ph = (pg * DM_PAGE + (uint32_t) i) % (uint32_t) (1 + n % 3);
				page[i] = lut[ph * 256 + parent[i]];
			}
		}
		view_of(left, live, view);
		int32_t off = match_case ? 16 : (n % 2) ? (int32_t) (rnd() % 64) - 32 : 16;
		const uint8_t* lp = n % 4 == 0 ? NULL : view;
		round_trip(
			page, live, lp, parent, n % 5 == 0 ? NULL : module, lut, 1 + n % 3, 48 + n % 7, &pm,
			off, match_case ? 0u : (uint32_t) (n % 16), n % 2 ? &cm : NULL, counts
		);
	}
	bitmap_tiers();
	fuzz_decode();
	cross_page();
	parity();
	for (int q = 0; q < NPREDS; q++)
		CHECK(counts[q] > 0, "predictor %d never round-tripped", PREDS[q]);
	printf(
		"test_codec: %d checks, %d failures, %d predictors x 400 pages\n", checks, failures, NPREDS
	);
	dm_mem_free(&cm);
	dm_mem_free(&pm);
	free(left);
	free(parent);
	free(module);
	free(page);
	free(live);
	free(view);
	free(lut);
	return failures ? 1 : 0;
}
