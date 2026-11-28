#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"

void dm_price_internal_set_c_max(int c);

static uint64_t rs = 0x853C49E6748FEA9Bull;

static uint32_t rnd(void) {
	rs ^= rs << 13;
	rs ^= rs >> 7;
	rs ^= rs << 17;
	return (uint32_t) (rs >> 11);
}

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

#define NPAGES 16

typedef struct {
	dm_row_sink base;
	dm_row rows[NPAGES * 2];
	int n;
} collect_rows;

static int put_row(dm_row_sink* s, const dm_row* r) {
	collect_rows* c = (collect_rows*) s;
	if (c->n >= NPAGES * 2) return DM_ELIMIT;
	c->rows[c->n++] = *r;
	return DM_OK;
}

typedef struct {
	dm_sample_sink base;
	int n;
	uint32_t page;
} collect_samples;

static int put_sample(dm_sample_sink* s, const dm_sample* x) {
	collect_samples* c = (collect_samples*) s;
	c->n++;
	c->page = x->page;
	return DM_OK;
}

typedef struct {
	dm_row_sink base;
	int n, flagged;
} count_rows;

static int put_count(dm_row_sink* s, const dm_row* r) {
	count_rows* c = (count_rows*) s;
	c->n++;
	c->flagged += (r->flags & DM_ROW_VERIFIED) != 0;
	return DM_OK;
}

static void fill_page(dm_mem* m, uint32_t p, const uint8_t* src) {
	uint8_t* d = dm_mem_page_rw(m, p);
	memcpy(d, src, DM_PAGE);
}

int main(void) {
	dm_price_internal_set_c_max(8);

	dm_mem cur, par;
	dm_mem_init(&cur, NPAGES * DM_PAGE);
	dm_mem_init(&par, NPAGES * DM_PAGE);
	uint8_t page[DM_PAGE];
	for (uint32_t p = 0; p < NPAGES; p++) {
		for (int i = 0; i < DM_PAGE; i++) page[i] = (uint8_t) rnd();
		fill_page(&par, p, page);
	}
	// p0 zero; p1 unchanged; p2 ramp; p3 dead; p4 noise; the rest a copy of the parent
	memset(page, 0, DM_PAGE);
	fill_page(&cur, 0, page);
	fill_page(&cur, 1, dm_mem_page(&par, 1));
	for (int i = 0; i < DM_PAGE; i++) page[i] = (uint8_t) i;
	fill_page(&cur, 2, page);
	fill_page(&cur, 3, dm_mem_page(&par, 3));
	for (int i = 0; i < DM_PAGE; i++) page[i] = (uint8_t) rnd();
	fill_page(&cur, 4, page);
	for (uint32_t p = 5; p < NPAGES; p++) fill_page(&cur, p, dm_mem_page(&par, p));

	// the dead page is the one whole-page range; the allocator family makes the regions real
	dm_alloc_map live = {0};
	strcpy(live.family, "tinyimg-list");
	live.confidence = 1.0;
	uint64_t dead[1][2] = {{3 * DM_PAGE, 4 * DM_PAGE}};
	live.ranges = dead;
	live.nranges = 1;
	live.dead_bytes = DM_PAGE;

	collect_rows rows = {{put_row, NULL}, {0}, 0};
	dm_price_cfg cfg = {0};
	cfg.bin_id = 7;
	cfg.snap_id = 1;
	cfg.family = 3;
	cfg.split = 0;
	cfg.sample_threshold = 2048;
	cfg.verify = 1;
	cfg.time_decode_every = 4;
	dm_price_stats st;
	dm_error err = {0};
	int rc = dm_price_snapshot(&cfg, &cur, &par, NULL, &live, &rows.base, NULL, &st, &err);
	CHECK(rc == DM_OK, "price rc %d (%s)", rc, err.msg);
	CHECK(rows.n == NPAGES, "%d rows, expected %d", rows.n, NPAGES);
	CHECK(
		st.pages == NPAGES && st.dead_pages == 1, "pages %llu dead %llu",
		(unsigned long long) st.pages, (unsigned long long) st.dead_pages
	);
	CHECK(st.verify_failures == 0, "verify failures %llu", (unsigned long long) st.verify_failures);
	CHECK(st.verified == NPAGES, "verified %llu of %d", (unsigned long long) st.verified, NPAGES);
	CHECK(
		rows.rows[0].best == DM_P_ZERO && rows.rows[0].cost[DM_P_ZERO] == 4,
		"zero page best %d cost %u", rows.rows[0].best, rows.rows[0].cost[DM_P_ZERO]
	);
	CHECK(
		rows.rows[1].best == DM_P_TEMPORAL && rows.rows[1].cost[DM_P_TEMPORAL] == 4,
		"unchanged page best %d cost %u", rows.rows[1].best, rows.rows[1].cost[DM_P_TEMPORAL]
	);
	CHECK(rows.rows[1].changed == 0, "unchanged page changed %u", rows.rows[1].changed);
	// the ramp repeats every 256 bytes, so zstd-1 beats stride1
	CHECK(
		rows.rows[2].best == DM_P_ZSTD1 &&
			rows.rows[2].cost[DM_P_ZSTD1] < rows.rows[2].cost[DM_P_STRIDE1] &&
			rows.rows[2].cost[DM_P_STRIDE1] < 1600,
		"ramp page best %d zstd1 %u stride1 %u", rows.rows[2].best, rows.rows[2].cost[DM_P_ZSTD1],
		rows.rows[2].cost[DM_P_STRIDE1]
	);
	CHECK(
		rows.rows[3].best == DM_P_ZERO && rows.rows[3].cost[DM_P_ZERO] == 4 &&
			rows.rows[3].live == 0,
		"dead page best %d live %u", rows.rows[3].best, rows.rows[3].live
	);
	CHECK(rows.rows[4].best == DM_P_RAW, "noise page best %d", rows.rows[4].best);
	CHECK(rows.rows[0].flags & DM_ROW_KEYFRAME, "page 0 not a keyframe");
	CHECK(rows.rows[0].flags & DM_ROW_PARENT, "page 0 lost its parent flag");
	CHECK(rows.rows[3].flags & DM_ROW_ALLOC, "allocator flag missing");
	CHECK(rows.rows[0].family == 3 && rows.rows[0].bin_id == 7, "row ids");
	CHECK(st.best_count[DM_P_ZERO] >= 1, "best_count zero");
	CHECK(st.zero_pages >= 1, "zero page count");
	CHECK(st.cost_oracle <= st.cost_exact, "oracle above exact-only");

	collect_samples sm = {{put_sample, NULL}, 0, 0};
	collect_rows r2 = {{put_row, NULL}, {0}, 0};
	rc = dm_price_snapshot(&cfg, &cur, &par, NULL, &live, &r2.base, &sm.base, &st, &err);
	CHECK(rc == DM_OK, "price with samples rc %d", rc);
	CHECK(
		sm.n == 1 && sm.page == 4,
		"samples written %d (last page %u), expected the noise page only", sm.n, sm.page
	);
	CHECK(st.samples_written == 1, "samples_written %llu", (unsigned long long) st.samples_written);

	// verify rate: 0 never, 1 every page, N a deterministic 1 in N that sets the row flag
	enum
	{
		BIG = 512
	};
	dm_mem big;
	dm_mem_init(&big, BIG * DM_PAGE);
	for (uint32_t p = 0; p < BIG; p++) {
		for (int i = 0; i < DM_PAGE; i++) page[i] = (uint8_t) (rnd() % 3 ? i : rnd());
		fill_page(&big, p, page);
	}
	static const int rates[] = {0, 1, 16};
	uint64_t sampled_flags[2] = {0, 0};
	for (int q = 0; q < 3; q++) {
		for (int rep = 0; rep < 2; rep++) {
			count_rows rb = {{put_count, NULL}, 0, 0};
			dm_price_cfg vc = cfg;
			vc.verify = rates[q];
			vc.time_decode_every = 0;
			rc = dm_price_snapshot(&vc, &big, NULL, NULL, NULL, &rb.base, NULL, &st, &err);
			CHECK(
				rc == DM_OK && st.verify_failures == 0, "rate %d rc %d failures %llu", rates[q], rc,
				(unsigned long long) st.verify_failures
			);
			uint64_t flagged = (uint64_t) rb.flagged;
			CHECK(
				rb.n == BIG && flagged == st.verified, "rate %d flags %llu, stats %llu", rates[q],
				(unsigned long long) flagged, (unsigned long long) st.verified
			);
			if (rates[q] == 0)
				CHECK(st.verified == 0, "rate 0 verified %llu", (unsigned long long) st.verified);
			if (rates[q] == 1)
				CHECK(st.verified == BIG, "rate 1 verified %llu", (unsigned long long) st.verified);
			if (rates[q] == 16) {
				CHECK(
					st.verified >= 12 && st.verified <= 60, "rate 16 verified %llu of %d",
					(unsigned long long) st.verified, BIG
				);
				sampled_flags[rep] = st.verified;
			}
		}
	}
	CHECK(
		sampled_flags[0] == sampled_flags[1], "rate 16 not deterministic: %llu then %llu",
		(unsigned long long) sampled_flags[0], (unsigned long long) sampled_flags[1]
	);
	dm_mem_free(&big);

	dm_mem_free(&cur);
	dm_mem_free(&par);
	printf("test_price: %d checks, %d failures, %d planted pages\n", checks, failures, NPAGES);
	return failures ? 1 : 0;
}
