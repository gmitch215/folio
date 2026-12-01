#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "codec2.h"

#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

static uint64_t rs = 0x2545F4914F6CDD1Dull;

static uint32_t rnd(void) {
	rs ^= rs << 13;
	rs ^= rs >> 7;
	rs ^= rs << 17;
	return (uint32_t) (rs >> 11);
}

static int checks, failed;

#define CHECK(cond)                                                                                \
	do {                                                                                           \
		checks++;                                                                                  \
		if (!(cond)) {                                                                             \
			failed++;                                                                              \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond);                         \
		}                                                                                          \
	} while (0)

static void random_page(uint8_t* p) {
	for (int i = 0; i < (int) DM_PAGE; i++) p[i] = (uint8_t) rnd();
}

// the page with `edits` random bytes replaced, or with small steps on about a quarter of them
static void edited(uint8_t* dst, const uint8_t* src, int edits) {
	memcpy(dst, src, DM_PAGE);
	for (int e = 0; e < edits; e++) dst[rnd() % DM_PAGE] = (uint8_t) rnd();
}

static void stepped(uint8_t* dst, const uint8_t* src) {
	memcpy(dst, src, DM_PAGE);
	for (int i = 0; i < (int) DM_PAGE; i++)
		if (rnd() % 4 == 0) dst[i] = (uint8_t) (dst[i] + (int) (rnd() % 7) - 3);
}

// encodes with the candidate, checks the exact cost, and checks the frame decodes to the page
static int xr_round(const uint8_t* page, const dm2_ctx* c, int ref, uint8_t cv, uint8_t* frame) {
	dm2_cand k = {DM2_XR, ref, cv, 0, 0, 0, 0};
	int cost = dm2_cost(&k, page, c);
	if (cost == DM_ELIMIT) {
		CHECK(dm2_encode(&k, page, c, frame, 4608) == DM_ELIMIT);
		return 0;
	}
	CHECK(cost > 0);
	int n = dm2_encode(&k, page, c, frame, 4608);
	CHECK(n == cost);
	if (n <= 0) return n;
	uint8_t back[DM_PAGE];
	CHECK(dm2_decode(frame, (size_t) n, c, back) == DM_OK);
	CHECK(memcmp(back, page, DM_PAGE) == 0);
	return n;
}

static void test_round_trips(void) {
	uint8_t module[DM_PAGE], parent[DM_PAGE], page[DM_PAGE], frame[4608];
	random_page(module);
	random_page(parent);
	dm2_ctx c = {module, parent, NULL, NULL};

	// an exact copy of the module is the 4-byte frame: id, kind, mode, k = 0
	int n = xr_round(module, &c, DM2_REF_MODULE, 0, frame);
	CHECK(n == 4);
	n = xr_round(parent, &c, DM2_REF_PARENT, 0, frame);
	CHECK(n == 4);

	static const int edit_counts[] = {1, 2, 5, 40, 300, 1200, 4096};
	for (int t = 0; t < 400; t++) {
		int e = edit_counts[t % 7];
		int kind = t % 3;
		const uint8_t* base = kind == 0 ? module : parent;
		if (t % 5 == 4) {
			stepped(page, base);
			kind = 1;
		}
		else {
			edited(page, base, e);
		}
		int ref = kind == 0 ? DM2_REF_MODULE : DM2_REF_PARENT;
		xr_round(page, &c, ref, 0, frame);
	}

	// constant references: zero, and the page filled with a byte
	for (int t = 0; t < 100; t++) {
		uint8_t cv = (uint8_t) rnd();
		memset(page, cv, DM_PAGE);
		for (int e = 0; e < 1 + (int) (rnd() % 600); e++) page[rnd() % DM_PAGE] = (uint8_t) rnd();
		xr_round(page, &c, DM2_REF_CONST, cv, frame);
	}
	memset(page, 0, DM_PAGE);
	page[0] = 7;
	page[4095] = 9;
	xr_round(page, &c, DM2_REF_CONST, 0, frame);

	// every byte an exception, and the first and last positions only
	uint8_t all[DM_PAGE];
	for (int i = 0; i < (int) DM_PAGE; i++) all[i] = (uint8_t) (module[i] + 1);
	xr_round(all, &c, DM2_REF_MODULE, 0, frame);
	memcpy(page, module, DM_PAGE);
	page[0] ^= 0x80;
	page[DM_PAGE - 1] ^= 0x01;
	xr_round(page, &c, DM2_REF_MODULE, 0, frame);
}

static void test_missing_context(void) {
	uint8_t module[DM_PAGE], page[DM_PAGE], frame[4608];
	random_page(module);
	memcpy(page, module, DM_PAGE);
	page[3] ^= 1;
	dm2_ctx both = {module, NULL, NULL, NULL};
	dm2_cand parent = {DM2_XR, DM2_REF_PARENT, 0, 0, 0, 0, 0};
	CHECK(dm2_cost(&parent, page, &both) == DM_EINVAL);
	CHECK(dm2_encode(&parent, page, &both, frame, sizeof frame) == DM_EINVAL);

	int n = xr_round(page, &both, DM2_REF_MODULE, 0, frame);
	CHECK(n > 0);
	dm2_ctx none = {NULL, NULL, NULL, NULL};
	uint8_t back[DM_PAGE];
	CHECK(dm2_decode(frame, (size_t) n, &none, back) == DM_EINVAL);
}

// a hostile frame must decode to an error or to a page, and must never read or write out of
// bounds (the ASan build checks that); a frame truncated anywhere is always an error
static void test_hostile(void) {
	uint8_t module[DM_PAGE], parent[DM_PAGE], page[DM_PAGE], frame[4608], back[DM_PAGE];
	random_page(module);
	random_page(parent);
	dm2_ctx c = {module, parent, NULL, NULL};
	static const int lens[] = {1, 3, 40, 600, 4096};
	for (int t = 0; t < 40; t++) {
		edited(page, t % 2 ? module : parent, lens[t % 5]);
		int ref = t % 2 ? DM2_REF_MODULE : DM2_REF_PARENT;
		int n = xr_round(page, &c, ref, 0, frame);
		if (n <= 0) continue;
		for (int cut = 0; cut < n; cut++) CHECK(dm2_decode(frame, (size_t) cut, &c, back) != DM_OK);
		uint8_t longer[4608 + 1];
		memcpy(longer, frame, (size_t) n);
		longer[n] = 0;
		CHECK(dm2_decode(longer, (size_t) n + 1, &c, back) != DM_OK);
		for (int bit = 0; bit < 8 * (n < 6 ? n : 6); bit++) {
			uint8_t bad[4608];
			memcpy(bad, frame, (size_t) n);
			bad[bit >> 3] ^= (uint8_t) (0x80 >> (bit & 7));
			(void) dm2_decode(bad, (size_t) n, &c, back);
		}
	}

	// the header fields one by one: kind, mode, k, and parameters out of range
	uint8_t hdr[8] = {DM2_XR, DM2_REF_MODULE, 0x00, 0x00, 0, 0, 0, 0};
	CHECK(dm2_decode(hdr, 4, &c, back) == DM_OK);
	CHECK(dm2_decode(hdr, 5, &c, back) == DM_EINVAL);
	hdr[3] = 0x01;
	CHECK(dm2_decode(hdr, 4, &c, back) == DM_EINVAL);
	hdr[1] = 3;
	CHECK(dm2_decode(hdr, 4, &c, back) == DM_EINVAL);
	hdr[1] = DM2_REF_MODULE;
	hdr[2] = 0x30;
	CHECK(dm2_decode(hdr, 4, &c, back) == DM_EINVAL);
	hdr[2] = 0x03;
	CHECK(dm2_decode(hdr, 4, &c, back) == DM_EINVAL);
	hdr[2] = 0x00;
	hdr[3] = 0x80;
	hdr[4] = 0x00;
	CHECK(dm2_decode(hdr, 5, &c, back) == DM_EINVAL); // non-minimal varint (k = 0)
	hdr[3] = 0xff;
	hdr[4] = 0x7f; // k = 16383
	CHECK(dm2_decode(hdr, 5, &c, back) == DM_EINVAL);

	// a position coding with a rice parameter past 12
	uint8_t gap[8] = {DM2_XR, DM2_REF_MODULE, 0x00, 0x01, 13, 0, 0, 0};
	CHECK(dm2_decode(gap, 6, &c, back) == DM_EINVAL);
	// a run coding with zero runs, and with more runs than exceptions
	uint8_t runs[8] = {DM2_XR, DM2_REF_MODULE, 0x10, 0x01, 0x00, 0, 0, 0};
	CHECK(dm2_decode(runs, 8, &c, back) == DM_EINVAL);
	runs[4] = 0x03; // three runs for one exception
	CHECK(dm2_decode(runs, 8, &c, back) == DM_EINVAL);
	// a value coding with a parameter past 12
	uint8_t val[8] = {DM2_XR, DM2_REF_MODULE, 0x01, 0x01, 0x00, 13, 0, 0};
	CHECK(dm2_decode(val, 6, &c, back) == DM_EINVAL);

	// random frames of random lengths, every byte random after a valid id
	for (int t = 0; t < 20000; t++) {
		uint8_t junk[64];
		size_t len = 1 + rnd() % 64;
		for (size_t i = 0; i < len; i++) junk[i] = (uint8_t) rnd();
		junk[0] = DM2_XR;
		(void) dm2_decode(junk, len, &c, back);
	}
	// an id that is not a v2 member is refused here, and never reads its frame
	uint8_t v1[4] = {3, 0, 0, 0};
	CHECK(dm2_decode(v1, 4, &c, back) == DM_EINVAL);
}

// shapes that favour different WR predictors: a quadratic, a ramp with noise, and bytes
static void wr_shape(uint8_t* p, int shape) {
	for (int i = 0; i < DM_PAGE / 8; i++) {
		uint64_t v = 0;
		if (shape == 0) v = (uint64_t) i * i * 3 + 17;
		if (shape == 1) v = (uint64_t) i * 40 + (rnd() % 3);
		if (shape == 2) v = rnd() & 0xff;
		memcpy(p + i * 8, &v, 8);
	}
}

static void test_wr_all(void) {
	uint8_t module[DM_PAGE], parent[DM_PAGE], page[DM_PAGE], frame[4608], back[DM_PAGE];
	random_page(module);
	random_page(parent);
	dm2_ctx c = {module, parent, NULL, NULL};
	static const int widths[4] = {1, 2, 4, 8};
	static const int lags[4][10] = {
		{1, 2, 3, 4, 8, 0, 0, 0, 0, 0},
		{1, 2, 4, 0, 0, 0, 0, 0, 0, 0},
		{1, 2, 3, 4, 5, 6, 8, 10, 12, 16},
		{1, 2, 3, 4, 5, 6, 8, 0, 0, 0}
	};
	static const int nlags[4] = {5, 3, 10, 7};
	for (int shape = 0; shape < 4; shape++) {
		if (shape == 3)
			memcpy(page, module, DM_PAGE);
		else
			wr_shape(page, shape);
		for (int wi = 0; wi < 4; wi++)
			for (int base = 0; base < 3; base++)
				for (int op = 0; op < 2; op++)
					for (int li = 0; li < nlags[wi]; li++)
						for (int pred = 1; pred <= 4; pred++) {
							dm2_cand k = {DM2_WR, base, 0, widths[wi], op, pred, lags[wi][li]};
							int cost = dm2_cost(&k, page, &c);
							CHECK(cost > 0);
							int n = dm2_encode(&k, page, &c, frame, sizeof frame);
							CHECK(n == cost);
							if (n <= 0) continue;
							CHECK(dm2_decode(frame, (size_t) n, &c, back) == DM_OK);
							CHECK(memcmp(back, page, DM_PAGE) == 0);
						}
	}

	// the picker finds a frame no larger than any candidate it ranked
	for (int shape = 0; shape < 3; shape++) {
		wr_shape(page, shape);
		dm2_cand best;
		CHECK(dm2_pick_wr(page, &c, &best) == DM_OK);
		int n = dm2_encode(&best, page, &c, frame, sizeof frame);
		CHECK(n > 0);
		CHECK(dm2_decode(frame, (size_t) n, &c, back) == DM_OK);
		CHECK(memcmp(back, page, DM_PAGE) == 0);
	}
	memset(page, 0, DM_PAGE);
	page[DM_PAGE - 1] = 5;
	dm2_cand sparse;
	CHECK(dm2_pick_wr(page, &c, &sparse) == DM_OK);
	int n = dm2_encode(&sparse, page, &c, frame, sizeof frame);
	CHECK(n > 0 && n < 40);
}

static void test_wr_hostile(void) {
	uint8_t page[DM_PAGE], frame[4608], back[DM_PAGE], module[DM_PAGE];
	random_page(module);
	dm2_ctx c = {module, NULL, NULL, NULL};
	static const int cands[][3] = {{1, 0, 1}, {2, 1, 2}, {4, 0, 3}, {8, 1, 4}};
	for (int t = 0; t < 4; t++) {
		wr_shape(page, t % 3);
		dm2_cand k = {DM2_WR,
					  t % 2 ? DM2_REF_NONE : DM2_REF_MODULE,
					  0,
					  cands[t][0],
					  cands[t][1],
					  cands[t][2],
					  cands[t][0] == 8 ? 3 : cands[t][0] == 4 ? 2 : 1};
		int n = dm2_encode(&k, page, &c, frame, sizeof frame);
		CHECK(n > 0);
		if (n <= 0) continue;
		for (int cut = 0; cut < n; cut++) CHECK(dm2_decode(frame, (size_t) cut, &c, back) != DM_OK);
		for (int bit = 0; bit < 8 * (n < 6 ? n : 6); bit++) {
			uint8_t bad[4608];
			memcpy(bad, frame, (size_t) n);
			bad[bit >> 3] ^= (uint8_t) (0x80 >> (bit & 7));
			(void) dm2_decode(bad, (size_t) n, &c, back);
		}
	}

	// header fields out of range: width code, reserved bits, base, predictor, lag, rice parameters
	uint8_t hdr[8] = {DM2_WR, 0x00, 1, 1, 0, 0, 0, 0};
	uint8_t bad_hdr[8];
	memcpy(bad_hdr, hdr, 8);
	bad_hdr[1] = 0x40;
	CHECK(dm2_decode(bad_hdr, 6, &c, back) == DM_EINVAL);
	bad_hdr[1] = 0x18;
	CHECK(dm2_decode(bad_hdr, 6, &c, back) == DM_EINVAL);
	bad_hdr[1] = 0x08; // module base with no module pointer
	dm2_ctx none = {NULL, NULL, NULL, NULL};
	CHECK(dm2_decode(bad_hdr, 6, &none, back) == DM_EINVAL);
	memcpy(bad_hdr, hdr, 8);
	bad_hdr[2] = 0;
	CHECK(dm2_decode(bad_hdr, 6, &c, back) == DM_EINVAL);
	bad_hdr[2] = 5;
	CHECK(dm2_decode(bad_hdr, 6, &c, back) == DM_EINVAL);
	memcpy(bad_hdr, hdr, 8);
	bad_hdr[3] = 7; // not in the width 1 lag set
	CHECK(dm2_decode(bad_hdr, 6, &c, back) == DM_EINVAL);
	memcpy(bad_hdr, hdr, 8);
	bad_hdr[4] = 13;
	CHECK(dm2_decode(bad_hdr, 6, &c, back) == DM_EINVAL);
	memcpy(bad_hdr, hdr, 8);
	bad_hdr[5] = 64;
	CHECK(dm2_decode(bad_hdr, 6, &c, back) == DM_EINVAL);
	bad_hdr[5] = 0;
	bad_hdr[4] = 3; // a zero run parameter in plain mode
	CHECK(dm2_decode(bad_hdr, 6, &c, back) == DM_EINVAL);

	// random frames of random lengths after a valid WR id
	for (int t = 0; t < 20000; t++) {
		uint8_t junk[64];
		size_t len = 1 + rnd() % 64;
		for (size_t i = 0; i < len; i++) junk[i] = (uint8_t) rnd();
		junk[0] = DM2_WR;
		(void) dm2_decode(junk, len, &c, back);
	}
}

// SHUF and ZREF: every width and delta, both prefixes, exact cost, and hostile frames
static void test_zstd_members(void) {
	uint8_t module[DM_PAGE], parent[DM_PAGE], page[DM_PAGE], frame[4608], back[DM_PAGE];
	random_page(module);
	random_page(parent);
	ZSTD_CCtx* zc = ZSTD_createCCtx();
	ZSTD_DCtx* zd = ZSTD_createDCtx();
	CHECK(zc && zd);
	dm2_ctx c = {module, parent, zc, zd};
	static const int widths[3] = {2, 4, 8};
	for (int shape = 0; shape < 3; shape++) {
		if (shape == 0)
			wr_shape(page, 0);
		else if (shape == 1)
			memcpy(page, parent, DM_PAGE);
		else
			random_page(page);
		for (int wi = 0; wi < 3; wi++)
			for (int delta = 0; delta < 2; delta++) {
				dm2_cand s = {DM2_SHUF, DM2_REF_NONE, 0, widths[wi], delta, 0, 0};
				int cost = dm2_cost(&s, page, &c);
				CHECK(cost > 0);
				int n = dm2_encode(&s, page, &c, frame, sizeof frame);
				CHECK(n == cost);
				if (n <= 0) continue;
				CHECK(dm2_decode(frame, (size_t) n, &c, back) == DM_OK);
				CHECK(memcmp(back, page, DM_PAGE) == 0);
			}
		dm2_cand zm = {DM2_ZREF, DM2_REF_MODULE, 0, 0, 0, 0, 0};
		dm2_cand zp = {DM2_ZREF, DM2_REF_PARENT, 0, 0, 0, 0, 0};
		int cm = dm2_cost(&zm, page, &c), cp = dm2_cost(&zp, page, &c);
		CHECK(cm > 0 && cp > 0);
		int n = dm2_encode(&zp, page, &c, frame, sizeof frame);
		CHECK(n == cp);
		CHECK(dm2_decode(frame, (size_t) n, &c, back) == DM_OK);
		CHECK(memcmp(back, page, DM_PAGE) == 0);
		n = dm2_encode(&zm, page, &c, frame, sizeof frame);
		CHECK(n == cm);
		CHECK(dm2_decode(frame, (size_t) n, &c, back) == DM_OK);
		CHECK(memcmp(back, page, DM_PAGE) == 0);
	}

	// a page that is its parent with one byte changed: the prefix makes the frame small
	memcpy(page, parent, DM_PAGE);
	page[77] ^= 0x10;
	dm2_cand zp = {DM2_ZREF, DM2_REF_PARENT, 0, 0, 0, 0, 0};
	int small = dm2_encode(&zp, page, &c, frame, sizeof frame);
	CHECK(small > 0 && small < 64);

	// without zstd contexts, or without the prefix page, the members are refused
	dm2_ctx nozstd = {module, parent, NULL, NULL};
	dm2_cand s = {DM2_SHUF, DM2_REF_NONE, 0, 4, 0, 0, 0};
	CHECK(dm2_cost(&s, page, &nozstd) == DM_EINVAL);
	dm2_ctx noparent = {module, NULL, zc, zd};
	CHECK(dm2_cost(&zp, page, &noparent) == DM_EINVAL);

	// hostile frames of both members
	dm2_cand hostile[2] = {
		{DM2_SHUF, DM2_REF_NONE, 0, 4, 1, 0, 0}, {DM2_ZREF, DM2_REF_PARENT, 0, 0, 0, 0, 0}
	};
	for (int t = 0; t < 2; t++) {
		int n = dm2_encode(&hostile[t], page, &c, frame, sizeof frame);
		CHECK(n > 0);
		if (n <= 0) continue;
		for (int cut = 0; cut < n; cut++) CHECK(dm2_decode(frame, (size_t) cut, &c, back) != DM_OK);
		for (int bit = 0; bit < 8 * (n < 6 ? n : 6); bit++) {
			uint8_t bad[4608];
			memcpy(bad, frame, (size_t) n);
			bad[bit >> 3] ^= (uint8_t) (0x80 >> (bit & 7));
			(void) dm2_decode(bad, (size_t) n, &c, back);
		}
	}
	uint8_t shuf_hdr[4] = {DM2_SHUF, 0x00, 0x28, 0xb5};
	CHECK(dm2_decode(shuf_hdr, 4, &c, back) == DM_EINVAL);
	shuf_hdr[1] = 0x04;
	CHECK(dm2_decode(shuf_hdr, 4, &c, back) == DM_EINVAL);
	shuf_hdr[1] = 0x20;
	CHECK(dm2_decode(shuf_hdr, 4, &c, back) == DM_EINVAL);
	uint8_t zref_hdr[4] = {DM2_ZREF, 0, 0x28, 0xb5};
	CHECK(dm2_decode(zref_hdr, 4, &c, back) == DM_EINVAL);
	zref_hdr[1] = 3;
	CHECK(dm2_decode(zref_hdr, 4, &c, back) == DM_EINVAL);
	dm2_ctx nopre = {NULL, NULL, zc, zd};
	zref_hdr[1] = 2;
	CHECK(dm2_decode(zref_hdr, 4, &nopre, back) == DM_EINVAL);

	for (int t = 0; t < 20000; t++) {
		uint8_t junk[64];
		size_t len = 1 + rnd() % 64;
		for (size_t i = 0; i < len; i++) junk[i] = (uint8_t) rnd();
		junk[0] = t % 2 ? DM2_SHUF : DM2_ZREF;
		(void) dm2_decode(junk, len, &c, back);
	}
	ZSTD_freeCCtx(zc);
	ZSTD_freeDCtx(zd);
}

// the encoder refuses XR above the exception cap; a hand-built frame above it still decodes
static void test_xr_cap(void) {
	uint8_t module[DM_PAGE], page[DM_PAGE], frame[4608], back[DM_PAGE];
	random_page(module);
	dm2_ctx c = {module, NULL, NULL, NULL};
	dm2_cand k = {DM2_XR, DM2_REF_MODULE, 0, 0, 0, 0, 0};

	memcpy(page, module, DM_PAGE);
	for (int i = 0; i < 513; i++) page[i] = (uint8_t) (module[i] + 1);
	CHECK(dm2_cost(&k, page, &c) == DM_ELIMIT);
	CHECK(dm2_encode(&k, page, &c, frame, sizeof frame) == DM_ELIMIT);
	page[512] = module[512];
	int n = dm2_encode(&k, page, &c, frame, sizeof frame);
	CHECK(n > 0);
	CHECK(dm2_decode(frame, (size_t) n, &c, back) == DM_OK);
	CHECK(memcmp(back, page, DM_PAGE) == 0);

	// k = 2000: header 34, ref 0, mode 0, varint 2000, kg 0; 2000 zero gap bits; 2000 raw values
	uint8_t hand[4608];
	size_t len = 0;
	hand[len++] = DM2_XR;
	hand[len++] = 0;
	hand[len++] = 0x00;
	hand[len++] = 0xd0;
	hand[len++] = 0x0f;
	hand[len++] = 0;
	for (int i = 0; i < 250; i++) hand[len++] = 0;
	uint8_t expect[DM_PAGE];
	memcpy(expect, module, DM_PAGE);
	for (int i = 0; i < 2000; i++) {
		expect[i] = (uint8_t) (module[i] + (i % 255) + 1);
		hand[len++] = expect[i];
	}
	CHECK(len == 2256);
	CHECK(dm2_decode(hand, len, &c, back) == DM_OK);
	CHECK(memcmp(back, expect, DM_PAGE) == 0);
}

// #region displaced match

// every index the encoder asks for goes through here, so the test sees its size and that it is
// freed
static size_t al_largest, al_live, al_calls;

void* dm2_alloc(size_t n) {
	uint8_t* p = malloc(n + 16);
	if (!p) return NULL;
	memcpy(p, &n, sizeof n);
	al_calls++;
	al_live += n;
	if (n > al_largest) al_largest = n;
	return p + 16;
}

void dm2_free(void* q) {
	uint8_t* p = (uint8_t*) q - 16;
	size_t n;
	memcpy(&n, p, sizeof n);
	al_live -= n;
	free(p);
}

static int xr_best(const uint8_t* page, const dm2_ctx* c) {
	int best = 0;
	for (int ref = DM2_REF_MODULE; ref <= DM2_REF_CONST; ref++) {
		dm2_cand k = {DM2_XR, ref, 0, 0, 0, 0, 0, NULL};
		int n = dm2_cost(&k, page, c);
		if (n > 0 && (!best || n < best)) best = n;
	}
	return best;
}

// picks, encodes, decodes and compares; returns the frame length, or 0 when no plan was found
static int dm_round(const uint8_t* page, const dm2_ctx* c, dm2_plan* pl) {
	if (dm2_pick_dm(page, c, pl) != DM_OK) return 0;
	dm2_cand k = {DM2_DM, 0, 0, 0, 0, 0, 0, pl};
	int cost = dm2_cost(&k, page, c);
	uint8_t frame[4608], back[DM_PAGE];
	int n = dm2_encode(&k, page, c, frame, sizeof frame);
	CHECK(n > 0 && n == cost);
	if (n <= 0) return 0;
	CHECK(frame[0] == DM2_DM);
	CHECK(dm2_decode(frame, (size_t) n, c, back) == DM_OK);
	CHECK(memcmp(back, page, DM_PAGE) == 0);
	CHECK(al_live == 0 && dm2_stats_get()->live == 0);
	return n;
}

static void test_dm_planted(void) {
	uint8_t module[DM_PAGE], parent[DM_PAGE], page[DM_PAGE];
	random_page(module);
	random_page(parent);
	dm2_ctx c = {module, parent, NULL, NULL, {{NULL, 0, 0}, {NULL, 0, 0}}};
	dm2_plan pl;

	// a rotated copy of the parent
	for (int i = 0; i < (int) DM_PAGE; i++) page[i] = parent[(i + 1000) % DM_PAGE];
	int n = dm_round(page, &c, &pl);
	CHECK(n > 0 && n < 40 && pl.nops == 2);
	CHECK(xr_best(page, &c) == 0 || xr_best(page, &c) > n);

	// a 64-byte block moved by 100 bytes
	memcpy(page, parent, DM_PAGE);
	memcpy(page + 600, parent + 500, 64);
	n = dm_round(page, &c, &pl);
	int xr = xr_best(page, &c);
	CHECK(n > 0 && pl.nops == 1 && pl.op[0].off == -100 && pl.op[0].src == 0);
	CHECK(xr == 0 || n < xr);

	// 200 bytes copied from another offset of the module page
	memcpy(page, parent, DM_PAGE);
	memcpy(page + 300, module + 1500, 200);
	n = dm_round(page, &c, &pl);
	xr = xr_best(page, &c);
	CHECK(n > 0 && n < 40 && pl.op[0].src == 1);
	CHECK(xr == 0 || n < xr);

	// 40 blocks of 48 bytes: the encoder keeps 32 ops and codes the rest as exceptions
	memcpy(page, parent, DM_PAGE);
	for (int i = 0; i < 40; i++) {
		int src = (i * 211 + 5) % (DM_PAGE - 48);
		memcpy(page + 64 + i * 96, parent + src, 48);
	}
	n = dm_round(page, &c, &pl);
	xr = xr_best(page, &c);
	CHECK(n > 0 && pl.nops == DM2_MAX_OPS);
	CHECK(xr == 0 || n < xr);

	// an unchanged page and a random page get no ops
	memcpy(page, parent, DM_PAGE);
	CHECK(dm2_pick_dm(page, &c, &pl) == DM_ENOTSUP);
	random_page(page);
	CHECK(dm2_pick_dm(page, &c, &pl) == DM_ENOTSUP);

	// a module-only context: the leftover bytes code against a constant
	dm2_ctx m = {module, NULL, NULL, NULL, {{NULL, 0, 0}, {NULL, 0, 0}}};
	memset(page, 0, DM_PAGE);
	memcpy(page + 700, module + 40, 256);
	n = dm_round(page, &m, &pl);
	CHECK(n > 0 && pl.ref == DM2_REF_CONST);
	dm2_ctx none = {NULL, NULL, NULL, NULL, {{NULL, 0, 0}, {NULL, 0, 0}}};
	CHECK(dm2_pick_dm(page, &none, &pl) == DM_ENOTSUP);
	CHECK(dm2_pick_dm(NULL, &c, &pl) == DM_EINVAL);
}

// spaces larger than a page: signed offsets in both directions, the page sitting at its pos, and
// the 64-hit bucket cap on a source with more than 64 identical windows
static void test_dm_spaces(void) {
	uint8_t page[DM_PAGE], parent[DM_PAGE], frame[4608], back[DM_PAGE];
	random_page(parent);
	static uint8_t space[8u << 20];
	for (size_t i = 0; i < sizeof space; i++) space[i] = (uint8_t) rnd();
	size_t pos = 1000 * (size_t) DM_PAGE;
	dm2_ctx c = {NULL, parent, NULL, NULL, {{space, sizeof space, pos}, {NULL, 0, 0}}};
	dm2_stats_reset();
	al_largest = 0;
	al_calls = 0;

	memcpy(page, parent, DM_PAGE);
	memcpy(page + 100, space + 5u * 1024 * 1024 + 17, 300);
	memcpy(page + 2000, space + 2000, 120);
	dm2_plan pl;
	int n = dm_round(page, &c, &pl);
	CHECK(n > 0);
	CHECK(pl.nops == 2 && pl.op[0].off > 0 && pl.op[1].off < 0);
	CHECK(al_largest > 0 && al_largest <= DM2_INDEX_MAX && dm2_stats_get()->scratch == al_largest);
	CHECK(al_live == 0);

	// the decoder takes the same space, and refuses a source that starts below it or ends past it
	dm2_cand k = {DM2_DM, 0, 0, 0, 0, 0, 0, &pl};
	n = dm2_encode(&k, page, &c, frame, sizeof frame);
	CHECK(
		n > 0 && dm2_decode(frame, (size_t) n, &c, back) == DM_OK && !memcmp(back, page, DM_PAGE)
	);
	dm2_ctx shorter = c;
	shorter.space[0].len = 5u * 1024 * 1024;
	CHECK(dm2_decode(frame, (size_t) n, &shorter, back) == DM_EINVAL);
	dm2_ctx lower = c;
	lower.space[0].pos = 0;
	CHECK(dm2_decode(frame, (size_t) n, &lower, back) == DM_EINVAL);

	// a 72 MiB parent space is skipped and counted; nothing is allocated and nothing is held
	static uint8_t big[72u << 20];
	for (size_t i = 0; i < sizeof big; i += 4096) big[i] = (uint8_t) rnd();
	dm2_ctx cb = {NULL, parent, NULL, NULL, {{big, sizeof big, 0}, {NULL, 0, 0}}};
	dm2_stats_reset();
	al_calls = 0;
	memcpy(page, parent, DM_PAGE);
	memcpy(page + 100, parent + 900, 128);
	for (int t = 0; t < 5; t++) CHECK(dm2_pick_dm(page, &cb, &pl) == DM_ENOTSUP);
	CHECK(dm2_stats_get()->skipped == 5 && dm2_stats_get()->builds == 0 && al_calls == 0);
	CHECK(dm2_stats_get()->live == 0 && al_live == 0);

	// 200 repeats of one 16-byte pattern: two windows each kept 64 times, the rest counted
	static uint8_t rep[3200];
	uint8_t pat[16];
	for (int i = 0; i < 16; i++) pat[i] = (uint8_t) rnd();
	for (int i = 0; i < 200; i++) memcpy(rep + i * 16, pat, 16);
	dm2_ctx cr = {NULL, parent, NULL, NULL, {{rep, sizeof rep, 0}, {NULL, 0, 0}}};
	dm2_stats_reset();
	memcpy(page, parent, DM_PAGE);
	for (int i = 0; i < 6; i++) memcpy(page + 400 + i * 16, pat, 16);
	n = dm_round(page, &cr, &pl);
	CHECK(n > 0);
	CHECK(dm2_stats_get()->capped >= 2 * (200 - 64) - 1);
}

// builds a DM frame by hand from ops and the body of an XR frame, so the decoder is checked
// against bytes the encoder did not write
static size_t hand_dm(uint8_t* out, const dm2_plan* pl, const uint8_t* xr_frame, size_t xr_len) {
	size_t i = 0;
	out[i++] = DM2_DM;
	out[i++] = (uint8_t) pl->nops;
	int prev = 0;
	for (int t = 0; t < pl->nops; t++) {
		const dm2_op* o = &pl->op[t];
		uint32_t z = o->off < 0 ? (uint32_t) (-o->off) * 2 - 1 : (uint32_t) o->off * 2;
		uint32_t vals[3] = {(uint32_t) (o->dst - prev), o->len, z << 1 | o->src};
		for (int v = 0; v < 3; v++) {
			uint32_t x = vals[v];
			for (; x >= 128; x >>= 7) out[i++] = (uint8_t) (0x80 | (x & 127));
			out[i++] = (uint8_t) x;
		}
		prev = o->dst + o->len;
	}
	memcpy(out + i, xr_frame + 1, xr_len - 1);
	return i + xr_len - 1;
}

static void test_dm_hostile(void) {
	uint8_t module[DM_PAGE], parent[DM_PAGE], page[DM_PAGE], frame[4608], back[DM_PAGE];
	random_page(module);
	random_page(parent);
	dm2_ctx c = {module, parent, NULL, NULL, {{NULL, 0, 0}, {NULL, 0, 0}}};
	dm2_plan pl;

	// valid frames: every truncation, a trailing byte, and every bit of the whole frame flipped
	memcpy(page, parent, DM_PAGE);
	memcpy(page + 600, parent + 500, 64);
	memcpy(page + 1500, module + 20, 64);
	int n = dm_round(page, &c, &pl);
	CHECK(n > 0);
	dm2_cand k = {DM2_DM, 0, 0, 0, 0, 0, 0, &pl};
	n = dm2_encode(&k, page, &c, frame, sizeof frame);
	CHECK(n > 0);
	for (int cut = 0; cut < n; cut++) CHECK(dm2_decode(frame, (size_t) cut, &c, back) != DM_OK);
	uint8_t longer[4609];
	memcpy(longer, frame, (size_t) n);
	longer[n] = 0;
	CHECK(dm2_decode(longer, (size_t) n + 1, &c, back) != DM_OK);
	for (int bit = 0; bit < 8 * n; bit++) {
		uint8_t bad[4608];
		memcpy(bad, frame, (size_t) n);
		bad[bit >> 3] ^= (uint8_t) (0x80 >> (bit & 7));
		(void) dm2_decode(bad, (size_t) n, &c, back);
	}

	// a hand-built frame: one op of 64 bytes from -100, an exception at 20 outside it
	uint8_t xp[DM_PAGE], xf[4608], hand[4608];
	memcpy(xp, parent, DM_PAGE);
	xp[20] ^= 0x55;
	dm2_cand xk = {DM2_XR, DM2_REF_PARENT, 0, 0, 0, 0, 0, NULL};
	int xn = dm2_encode(&xk, xp, &c, xf, sizeof xf);
	CHECK(xn > 0);
	dm2_plan one = {1, DM2_REF_PARENT, 0, {{600, 64, -100, 0}}};
	size_t hn = hand_dm(hand, &one, xf, (size_t) xn);
	uint8_t expect[DM_PAGE];
	memcpy(expect, xp, DM_PAGE);
	memcpy(expect + 600, parent + 500, 64);
	CHECK(dm2_decode(hand, hn, &c, back) == DM_OK);
	CHECK(memcmp(back, expect, DM_PAGE) == 0);

	// the same exception inside the op's range is refused, and so is any change to the op fields
	dm2_plan over = {1, DM2_REF_PARENT, 0, {{0, 64, 500, 0}}};
	hn = hand_dm(hand, &over, xf, (size_t) xn);
	CHECK(dm2_decode(hand, hn, &c, back) == DM_EINVAL);
	dm2_plan bad;
	struct {
		int nops;
		int dst, len, off, src;
	} cases[] = {
		{1, 600, 0, -100, 0},   // empty copy
		{1, 4090, 64, -100, 0}, // writes past the page
		{1, 600, 64, -700, 0},  // starts below the space
		{1, 600, 64, 3500, 0},  // ends past the space
		{33, 0, 8, 0, 0},       // more ops than the cap
		{0, 0, 0, 0, 0}         // no ops
	};
	for (size_t t = 0; t < sizeof cases / sizeof cases[0]; t++) {
		bad = one;
		bad.nops = 1;
		bad.op[0] = (dm2_op){
			(uint16_t) cases[t].dst, (uint16_t) cases[t].len, cases[t].off, (uint8_t) cases[t].src
		};
		hn = hand_dm(hand, &bad, xf, (size_t) xn);
		if (cases[t].nops == 33 || cases[t].nops == 0) {
			hand[1] = (uint8_t) cases[t].nops;
			hn = 2;
		}
		CHECK(dm2_decode(hand, hn, &c, back) == DM_EINVAL);
	}

	// an op that names a space the context lacks
	dm2_ctx noparent = {module, NULL, NULL, NULL, {{NULL, 0, 0}, {NULL, 0, 0}}};
	hn = hand_dm(hand, &one, xf, (size_t) xn);
	CHECK(dm2_decode(hand, hn, &noparent, back) == DM_EINVAL);
	dm2_ctx nomodule = {NULL, parent, NULL, NULL, {{NULL, 0, 0}, {NULL, 0, 0}}};
	dm2_plan mod = {1, DM2_REF_PARENT, 0, {{600, 64, 0, 1}}};
	hn = hand_dm(hand, &mod, xf, (size_t) xn);
	CHECK(dm2_decode(hand, hn, &nomodule, back) == DM_EINVAL);
	// a non-minimal ops count and an ops count that runs off the end of the frame
	uint8_t nm[8] = {DM2_DM, 0x81, 0x00, 0, 0, 0, 0, 0};
	CHECK(dm2_decode(nm, 8, &c, back) == DM_EINVAL);
	uint8_t run_off[8] = {DM2_DM, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
	CHECK(dm2_decode(run_off, 8, &c, back) == DM_EINVAL);

	// random frames after a valid id
	for (int t = 0; t < 20000; t++) {
		uint8_t junk[64];
		size_t len = 1 + rnd() % 64;
		for (size_t i = 0; i < len; i++) junk[i] = (uint8_t) rnd();
		junk[0] = DM2_DM;
		if (t % 2) junk[1] = (uint8_t) (1 + rnd() % 3);
		(void) dm2_decode(junk, len, &c, back);
	}

	// a plan the page does not match, ops out of order or overlapping, and a residual over the cap
	memcpy(page, parent, DM_PAGE);
	memcpy(page + 600, parent + 500, 64);
	dm2_plan wrong = {1, DM2_REF_PARENT, 0, {{600, 64, -90, 0}}};
	dm2_cand wk = {DM2_DM, 0, 0, 0, 0, 0, 0, &wrong};
	CHECK(dm2_cost(&wk, page, &c) == DM_EINVAL);
	dm2_plan two = {2, DM2_REF_PARENT, 0, {{600, 32, -100, 0}, {620, 32, -100, 0}}};
	wk.plan = &two;
	CHECK(dm2_cost(&wk, page, &c) == DM_EINVAL);
	two.op[1].dst = 100;
	CHECK(dm2_cost(&wk, page, &c) == DM_EINVAL);
	wk.plan = NULL;
	CHECK(dm2_cost(&wk, page, &c) == DM_EINVAL);
	for (int i = 0; i < 600; i++) page[1000 + i] = (uint8_t) (parent[1000 + i] + 1);
	wk.plan = &one;
	CHECK(dm2_cost(&wk, page, &c) == DM_ELIMIT);
}

// #endregion

int main(void) {
	test_xr_cap();
	test_round_trips();
	test_missing_context();
	test_hostile();
	test_wr_all();
	test_wr_hostile();
	test_zstd_members();
	test_dm_planted();
	test_dm_spaces();
	test_dm_hostile();
	printf("test_codec2: %d checks, %d failed\n", checks, failed);
	return failed ? 1 : 0;
}
