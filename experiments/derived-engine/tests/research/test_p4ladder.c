#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"
#include "p4ladder.h"

static uint64_t rs = 0x2545F4914F6CDD1Dull;

static uint8_t rnd8(void) {
	rs ^= rs << 13;
	rs ^= rs >> 7;
	rs ^= rs << 17;
	return (uint8_t) (rs >> 24);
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

#define N (128u * 1024u)
#define PAGE 4096u

static void fill_random(uint8_t* p, size_t n) {
	for (size_t i = 0; i < n; i++) p[i] = rnd8();
}

static void measure(
	const uint8_t* cur, const dm_alloc_map* cm, const uint8_t* par, const dm_alloc_map* pm,
	dm_p4_image* out
) {
	dm_error e = {0};
	int rc = dm_p4_measure(cur, N, cm, par, par ? N : 0, pm, out, &e);
	CHECK(rc == DM_OK, "measure failed: %s", e.msg);
}

static void test_exact_rungs(void) {
	uint8_t* cur = malloc(N);
	fill_random(cur, N);
	dm_p4_image m;
	measure(cur, NULL, NULL, NULL, &m);
	CHECK(
		m.raw == N && m.b0.coded == N, "B0 %llu, want image size %u",
		(unsigned long long) m.b0.coded, N
	);
	CHECK(m.b1.present && m.b1.verified, "B1 round trip");
	CHECK(m.b1.metadata == 4 * (N / PAGE), "B1 metadata %llu", (unsigned long long) m.b1.metadata);
	CHECK(m.b2_l3.present && m.b2_l3.verified, "B2 level 3 round trip");
	CHECK(m.b2_l19.present && m.b2_l19.verified, "B2 level 19 round trip");
	CHECK(!m.b3_page.present && !m.b5.present && !m.b4_l19.present, "no map, no parent: rungs off");
	free(cur);
}

// the copied page is a parent page at a new offset; only the parent prefix can match it
static void test_parent_page_hit(void) {
	uint8_t *par = malloc(N), *cur = malloc(N);
	fill_random(par, N);
	fill_random(cur, N);
	memcpy(cur + 20 * PAGE, par + 2 * PAGE, PAGE);
	dm_p4_image free_run, with_par;
	measure(cur, NULL, NULL, NULL, &free_run);
	measure(cur, NULL, par, NULL, &with_par);
	CHECK(with_par.b4_l19.present && with_par.b4_l19.verified, "B4 round trip");
	CHECK(
		free_run.b2_l19.coded - with_par.b4_l19.coded > 3000,
		"B4 %llu vs B2 %llu: the copied page did not hit the parent prefix",
		(unsigned long long) with_par.b4_l19.coded, (unsigned long long) free_run.b2_l19.coded
	);
	CHECK(
		with_par.cdc_present && with_par.cdc_share_any >= 0 && with_par.cdc_share_any <= 1,
		"cdc share range"
	);
	free(par);
	free(cur);
}

static void test_identical_parent(void) {
	uint8_t* par = malloc(N);
	fill_random(par, N);
	dm_p4_image m;
	measure(par, NULL, par, NULL, &m);
	CHECK(
		m.cdc_share_any == 1.0 && m.cdc_share_w64k == 1.0,
		"identical image: cdc shares %.3f %.3f, want 1", m.cdc_share_any, m.cdc_share_w64k
	);
	free(par);
}

// a free chunk with junk in it: zeroing the dead range must shrink B1 and B2
static void test_dead_zeroed(void) {
	uint8_t* cur = malloc(N);
	fill_random(cur, N);
	dm_alloc_map map;
	memset(&map, 0, sizeof map);
	uint64_t dead[1][2] = {{32u * 1024u, 64u * 1024u}};
	map.nranges = 1;
	map.ranges = dead;
	strcpy(map.family, "test");
	dm_p4_image exact, live;
	measure(cur, NULL, NULL, NULL, &exact);
	measure(cur, &map, NULL, NULL, &live);
	CHECK(live.dead_bytes == 32u * 1024u, "dead bytes %llu", (unsigned long long) live.dead_bytes);
	CHECK(live.b3_page.verified && live.b3_l19.verified, "B3 round trip");
	CHECK(
		(double) exact.b1.coded - (double) live.b3_page.coded > 26000,
		"B3 page %llu did not shrink B1 %llu", (unsigned long long) live.b3_page.coded,
		(unsigned long long) exact.b1.coded
	);
	CHECK(
		(double) exact.b2_l19.coded - (double) live.b3_l19.coded > 26000,
		"B3 whole %llu did not shrink B2 %llu", (unsigned long long) live.b3_l19.coded,
		(unsigned long long) exact.b2_l19.coded
	);
	free(cur);
}

// three blocks move or stay; one new block has no parent twin and must miss
static void test_block_moved(void) {
	uint8_t *par = malloc(N), *cur = malloc(N);
	fill_random(par, N);
	fill_random(cur, N);
	uint64_t pblk[3][2] = {{1024, 1536}, {4096, 4796}, {16384, 17284}};
	uint64_t cblk[4][2] = {{1024, 1536}, {4096, 4796}, {40960, 41860}, {70000, 70300}};
	memcpy(cur + 1024, par + 1024, 512);
	memcpy(cur + 4096, par + 4096, 700);
	memcpy(cur + 40960, par + 16384, 900);
	dm_alloc_map pm, cm;
	memset(&pm, 0, sizeof pm);
	memset(&cm, 0, sizeof cm);
	pm.nblocks = 3;
	pm.blocks = pblk;
	cm.nblocks = 4;
	cm.blocks = cblk;
	dm_p4_image m;
	measure(cur, &cm, par, &pm, &m);
	CHECK(m.b5.present, "B5 absent with blocks on both sides");
	CHECK(
		m.b5_hits == 3 && m.b5_misses == 1, "B5 hits %llu misses %llu, want 3 and 1",
		(unsigned long long) m.b5_hits, (unsigned long long) m.b5_misses
	);
	CHECK(m.b5.verified, "B5 miss stream round trip");
	CHECK(
		m.b5_hit_bytes == 512 + 700 + 900, "B5 hit bytes %llu", (unsigned long long) m.b5_hit_bytes
	);
	free(par);
	free(cur);
}

int main(void) {
	test_exact_rungs();
	test_parent_page_hit();
	test_identical_parent();
	test_dead_zeroed();
	test_block_moved();
	printf("test_p4ladder: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
