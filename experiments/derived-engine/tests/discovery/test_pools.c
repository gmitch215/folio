#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../../vendor/cjson/cJSON.h"
#include "lab.h"
#include "pools.h"
#include "safeio.h"
#include "stage.h"
#include "util.h"

static int t_n, t_f;

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		t_n++;                                                                                     \
		if (!(c)) {                                                                                \
			t_f++;                                                                                 \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
		}                                                                                          \
	} while (0)

// #region a GPU stand-in with the real one's global sample slots

static struct {
	const dm_sample* s[4];
	size_t n[4];
	int ready, fails, calls;
	const dm_sample* log[8192];
	size_t nlog;
} G;

int dm_gpu_init(uint64_t mem_cap, dm_error* err) {
	(void) mem_cap, (void) err;
	G.ready = 1;
	return DM_OK;
}

int dm_gpu_load(int slot, const dm_sample* s, size_t ns, dm_error* err) {
	if (!G.ready) return dm_err_set(err, DM_EINVAL, "gpu not ready");
	G.s[slot] = s;
	G.n[slot] = ns;
	return DM_OK;
}

int dm_gpu_screen(int slot, const dm_dsl* progs, size_t np, uint32_t* bits, dm_error* err) {
	G.calls++;
	if (!G.ready) {
		G.fails++;
		return dm_err_set(err, DM_EINVAL, "gpu not ready");
	}
	if (G.nlog < sizeof G.log / sizeof G.log[0]) G.log[G.nlog++] = G.s[slot];
	return dm_screen_cpu(DM_PATH_AUTO, 2, progs, np, G.s[slot], G.n[slot], bits);
}

void dm_gpu_shutdown(void) {
	memset(&G.s, 0, sizeof G.s);
	memset(&G.n, 0, sizeof G.n);
	G.ready = 0;
}

// #endregion

// #region fixtures

static uint64_t xs_state = 88172645463325252ull;

static uint64_t xs(void) {
	xs_state ^= xs_state << 13, xs_state ^= xs_state >> 7, xs_state ^= xs_state << 17;
	return xs_state;
}

static int cmp_u32(const void* a, const void* b) {
	uint32_t x = *(const uint32_t*) a, y = *(const uint32_t*) b;
	return x < y ? -1 : x > y;
}

static int exists(const char* root, const char* rel) {
	char p[1100];
	snprintf(p, sizeof p, "%s/%s", root, rel);
	return access(p, F_OK) == 0;
}

static char* slurp(const char* root, const char* rel) {
	char p[1100];
	snprintf(p, sizeof p, "%s/%s", root, rel);
	dm_buf b = {0};
	if (dm_read_file(p, &b, 1u << 24, NULL)) return NULL;
	dm_buf_put(&b, "", 1);
	return (char*) b.p;
}

static void file_sha(const char* root, const char* rel, char out[65]) {
	char p[1100];
	snprintf(p, sizeof p, "%s/%s", root, rel);
	int64_t sz;
	dm_error e;
	out[0] = 0;
	dm_sha256_file(p, out, &sz, &e);
}

typedef struct sset {
	dm_sample *tr, *va;
	size_t ntr, nva;
} sset;

// lab pages of the given archetypes; train and promotion samples (every fourth is validation)
static sset make_set(const int* arch, int na, uint64_t seed, int per) {
	sset z = {
		calloc((size_t) na * per, sizeof(dm_sample)), calloc((size_t) na * per, sizeof(dm_sample)),
		0, 0
	};
	dm_sample* s = calloc(1, sizeof *s);
	for (int a = 0; a < na; a++) {
		for (uint32_t i = 0; i < (uint32_t) (4 * per); i++) {
			dm_lab_gen(arch[a], seed, i, s, NULL);
			if (s->best_cost <= 2048) continue;
			s->family = (uint32_t) a * 8 + i % 8;
			s->snap_id = 1000 + (uint32_t) a * 100 + i % 100;
			if (i % 4 == 3 && z.nva < (size_t) na * per) {
				s->split = 1;
				z.va[z.nva++] = *s;
			}
			else if (z.ntr < (size_t) na * per) {
				s->split = 0;
				z.tr[z.ntr++] = *s;
			}
		}
	}
	free(s);
	return z;
}

static void free_set(sset* z) {
	free(z->tr);
	free(z->va);
}

static void write_samples(
	const char* root, const char* rel, const dm_sample* a, size_t na, const dm_sample* b, size_t nb
) {
	char p[1100], dir[1100];
	snprintf(p, sizeof p, "%s/%s", root, rel);
	snprintf(dir, sizeof dir, "%s", p);
	*strrchr(dir, '/') = 0;
	dm_mkdir_p(dir, NULL);
	FILE* f = fopen(p, "wb");
	for (size_t i = 0; i < na; i++) fwrite(&a[i], sizeof *a, 1, f);
	for (size_t i = 0; i < nb; i++) fwrite(&b[i], sizeof *b, 1, f);
	fclose(f);
}

// pool.bin, weights.f32 and pool.json of a pool the way the builder writes them
static void write_pool_dir(const char* root, const char* name, const sset* z, const char* sig) {
	char rel[200], dir[1100], p[1200];
	snprintf(rel, sizeof rel, "keep/discovery/%s/pool.bin", name);
	write_samples(root, rel, z->tr, z->ntr, z->va, z->nva);
	snprintf(dir, sizeof dir, "%s/keep/discovery/%s", root, name);
	snprintf(p, sizeof p, "%s/weights.f32", dir);
	FILE* f = fopen(p, "wb");
	for (size_t i = 0; i < z->ntr + z->nva; i++) {
		float w = 0.5f + (float) (xs() % 100) / 100.0f;
		fwrite(&w, 4, 1, f);
	}
	fclose(f);
	char js[300];
	snprintf(js, sizeof js, "{\"builder\":\"test\",\"signature\":\"%s\"}\n", sig);
	snprintf(p, sizeof p, "%s/pool.json", dir);
	dm_write_file(p, js, strlen(js), NULL);
}

static const char* SIG_A = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
static const char* SIG_B = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";

// #endregion

// #region restart layout

static int ctx_left_null(const dm_sample* s, dm_dsl_ctx* c) {
	dm_dsl_ctx_of(s, c);
	c->left = NULL;
	return 1;
}

static void test_restart_layout(void) {
	// one block of the whole page costs what the reference path costs, plus nothing
	dm_sample* s = calloc(1, sizeof *s);
	dm_rng r;
	dm_rng_seed(&r, 5);
	int same = 0, tried = 0;
	static const int ARCH[] = {LAB_P_PARADD, LAB_P_AVG2D, LAB_P_DDELTA,
							   LAB_P_PLANAR, LAB_RECORDS, LAB_GRADIENT};
	for (int i = 0; i < 200; i++) {
		dm_lab_gen(ARCH[i % 6], 3, (uint32_t) i, s, NULL);
		s->page = 0;
		dm_dsl p;
		dm_dsl_random(&r, 1 << (int) (dm_rng_below(&r, 4)), 7, 16, &p);
		if (!dm_dsl_valid(&p)) continue;
		dm_dsl_ctx c;
		ctx_left_null(s, &c);
		int nel = (int) DM_PAGE / p.w;
		tried++;
		same += dm_pool_restart_bytes(&p, &c, s->cur, nel) == dm_dsl_bytes(dm_dsl_ref_bits(&p, s));
	}
	CHECK(tried > 150 && same == tried);

	// encode, block decode and single reads agree for every width, and the size is the predicted
	// size
	static const char* PROG[] = {"w1 x1",           "w2 x1 x2 +", "w4 x1 x1 + x2 -", "w8 x1",
								 "w1 p x1 + p-1 -", "w4 m p +",   "w1 C S avg"};
	int ok_trip = 0, ok_size = 0, ok_get = 0, n = 0;
	for (int i = 0; i < 7; i++) {
		dm_dsl p;
		CHECK(dm_dsl_parse(PROG[i], &p, NULL) == DM_OK);
		for (uint32_t k = 0; k < 6; k++) {
			dm_lab_gen(ARCH[(i + (int) k) % 6], 7, k, s, NULL);
			dm_dsl_ctx c;
			ctx_left_null(s, &c);
			dm_buf enc = {0};
			uint8_t page[DM_PAGE];
			n++;
			int ok = dm_pool_restart_encode(&p, &c, s->cur, DM_POOL_R, &enc) == DM_OK;
			ok_size += ok && (int) enc.n == dm_pool_restart_bytes(&p, &c, s->cur, DM_POOL_R);
			ok_trip += ok &&
					   dm_pool_restart_decode(&p, &c, enc.p, enc.n, DM_POOL_R, page) == DM_OK &&
					   !memcmp(page, s->cur, DM_PAGE);
			int g = ok, nel = (int) DM_PAGE / p.w;
			for (int e = 0; g && e < nel; e += 37) {
				uint64_t v = 0, want = 0;
				for (int j = 0; j < p.w; j++) want |= (uint64_t) s->cur[e * p.w + j] << (8 * j);
				g = dm_pool_restart_get(&p, &c, enc.p, enc.n, DM_POOL_R, e, &v) == DM_OK &&
					v == want;
			}
			ok_get += g;
			CHECK(dm_pool_roundtrip(&p, &c, s->cur, DM_POOL_R, k + 1));
			dm_buf_free(&enc);
		}
	}
	CHECK(ok_trip == n && ok_size == n && ok_get == n);

	// a hand-computed layout: w1, lag 1, every byte 5. With the taps masked at each block start the
	// first element of a block is the raw value (zigzag 10), the other 63 are 0; k = 0; 64 blocks
	// of 74 bits
	dm_sample* h = calloc(1, sizeof *h);
	memset(h->cur, 5, DM_PAGE);
	dm_dsl p1;
	dm_dsl_parse("w1 x1", &p1, NULL);
	dm_dsl_ctx c1;
	ctx_left_null(h, &c1);
	CHECK(dm_pool_restart_bytes(&p1, &c1, h->cur, 64) == 2 + 2 * 63 + 592);
	CHECK(dm_pool_restart_bytes(&p1, &c1, h->cur, 4096) == 2 + (11 + 4095 + 7) / 8);
	uint32_t bits = 0;
	CHECK(dm_pool_restart_block_bits(&p1, &c1, h->cur, 64, 3, 0, &bits) == DM_OK && bits == 74);
	CHECK(dm_pool_restart_block_bits(&p1, &c1, h->cur, 64, 64, 0, &bits) == DM_EINVAL);
	dm_buf enc = {0};
	CHECK(
		dm_pool_restart_encode(&p1, &c1, h->cur, 64, &enc) == DM_OK && enc.n == 720 && enc.p[1] == 0
	);
	uint64_t v = 0;
	for (int b = 0; b < 64; b += 9)
		CHECK(dm_pool_restart_get(&p1, &c1, enc.p, enc.n, 64, b * 64, &v) == DM_OK && v == 5);
	// block offsets in the header are cumulative bit counts
	CHECK(enc.p[2] == 74 && enc.p[3] == 0 && enc.p[4] == 148 && enc.p[5] == 0);
	// a corrupt stream is refused
	uint8_t page[DM_PAGE];
	enc.p[1] = 9;
	CHECK(
		dm_pool_restart_decode(&p1, &c1, enc.p, enc.n, 64, page) != DM_OK ||
		memcmp(page, h->cur, DM_PAGE)
	);
	CHECK(dm_pool_restart_decode(&p1, &c1, enc.p, 1, 64, page) == DM_EINVAL);
	dm_buf_free(&enc);
	free(h);
	free(s);
}

// #endregion

// #region draw

static void test_draw_and_waterfill(void) {
	uint32_t q[3], cnt[3] = {20, 100, 1000};
	dm_pool_waterfill(cnt, 3, 300, q);
	CHECK(q[0] == 20 && q[1] == 100 && q[2] == 180);
	uint32_t c2[3] = {5, 5, 5}, q2[3];
	dm_pool_waterfill(c2, 3, 8, q2);
	CHECK(q2[0] + q2[1] + q2[2] == 8 && q2[0] <= 5 && q2[1] <= 5 && q2[2] <= 5);
	CHECK((q2[0] >= 2 && q2[1] >= 2 && q2[2] >= 2));
	uint32_t q3[3];
	dm_pool_waterfill(c2, 3, 100, q3);
	CHECK(q3[0] == 5 && q3[1] == 5 && q3[2] == 5);
	uint32_t c4[4] = {0, 7, 7, 700}, q4[4];
	dm_pool_waterfill(c4, 4, 60, q4);
	CHECK(q4[0] == 0 && q4[1] == 7 && q4[2] == 7 && q4[3] == 46);

	float w[200];
	for (int i = 0; i < 200; i++) w[i] = i < 50 ? 0.0f : i == 77 ? 40.0f : 1.0f;
	uint32_t a[30], b[30], c[30];
	size_t na = dm_pool_draw(w, 200, 30, 11, a), nb = dm_pool_draw(w, 200, 30, 11, b),
		   nc = dm_pool_draw(w, 200, 30, 12, c);
	CHECK(na == 30 && nb == 30 && nc == 30 && !memcmp(a, b, sizeof a) && memcmp(a, c, sizeof a));
	int zero = 0, dup = 0, heavy = 0, heavy_other = 0;
	for (size_t i = 0; i < na; i++) {
		zero += a[i] < 50;
		for (size_t j = 0; j < i; j++) dup += a[i] == a[j];
	}
	CHECK(zero == 0 && dup == 0);
	for (uint64_t seed = 0; seed < 200; seed++) {
		uint32_t o[10];
		dm_pool_draw(w, 200, 10, seed, o);
		for (int i = 0; i < 10; i++) heavy += o[i] == 77, heavy_other += o[i] == 120;
	}
	CHECK(heavy > 150 && heavy_other < 40);
	uint32_t few[200];
	CHECK(dm_pool_draw(w, 200, 500, 1, few) == 150);
	double x[5] = {1, 2, 3, 4, 5}, y[5] = {10, 20, 30, 40, 50}, z[5] = {5, 4, 3, 2, 1},
		   t1[4] = {1, 1, 2, 2}, t2[4] = {3, 3, 4, 4};
	CHECK(
		dm_pool_spearman(x, y, 5) > 0.999 && dm_pool_spearman(x, z, 5) < -0.999 &&
		dm_pool_spearman(t1, t2, 4) > 0.999
	);
	CHECK(dm_pool_spearman(x, y, 1) == 0);
}

// #endregion

static int valid_json(const char* root, const char* rel, double* epoch);

// #region the residual batch

static void test_q4_batch(const char* dir) {
	char root[700];
	snprintf(root, sizeof root, "%s/q4", dir);
	dm_mkdir_p(root, NULL);
	static const int ARCH[] = {LAB_RANDOM,    LAB_GRADIENT, LAB_RECORDS,  LAB_P_PARADD,
							   LAB_P_PARGRAD, LAB_P_XOR,    LAB_P_DDELTA, LAB_P_AVG2D};
	sset z = make_set(ARCH, 8, 9, 60);
	// every third train family is Q4 (snapshot ids 5000 and up), some samples carry the test split
	uint32_t q4ids[512];
	size_t nq = 0;
	size_t ntest = 0;
	for (size_t i = 0; i < z.ntr; i++) {
		if (z.tr[i].family % 3 == 0) {
			z.tr[i].snap_id = 5000 + (uint32_t) i;
			q4ids[nq++] = z.tr[i].snap_id;
		}
		if (i % 17 == 5) z.tr[i].split = 2, ntest++;
	}
	CHECK(nq > 64 && ntest > 5);
	for (size_t i = 0; i < z.nva; i++) {
		if (z.va[i].family % 3 == 0)
			z.va[i].snap_id = 6000 + (uint32_t) i, q4ids[nq++] = z.va[i].snap_id;
	}
	write_samples(root, "keep/samples/pool.bin", z.tr, z.ntr, z.va, z.nva);
	dm_error e;
	qsort(q4ids, nq, sizeof q4ids[0], cmp_u32);
	CHECK(dm_pool_q4_write(root, q4ids, nq, &e) == DM_OK);
	// the list round trips and a missing one reads as empty
	uint32_t* back;
	size_t nb;
	CHECK(dm_pool_q4_load(root, &back, &nb) == 1 && nb == nq && !memcmp(back, q4ids, nq * 4));
	CHECK(dm_pool_q4_has(back, nb, q4ids[3]) && !dm_pool_q4_has(back, nb, 7));
	free(back);
	CHECK(dm_pool_q4_load("/nonexistent-root", &back, &nb) == 0 && nb == 0);

	dm_discovery_internal_reset();
	dm_discovery_internal_knobs(0.2, 0, 1e9, 0.05);
	dm_discovery_internal_batches(64, 32);
	dm_discovery_internal_small(1);
	dm_discovery_set_shares(50, 30, 20);
	CHECK(dm_discovery_tick(root, 0, &e) == DM_OK);
	const dm_sample *tr, *va;
	size_t ntr, nva, nq4;
	CHECK(dm_discovery_internal_batch(0, &tr, &ntr, &va, &nva, &nq4) == 1);
	// half of the train batch is Q4, taken evenly over the Q4 families
	CHECK(ntr == 64 && nq4 == 32);
	size_t isq4 = 0, bad = 0;
	int famn[64] = {0}, pool_fam[64] = {0};
	for (size_t i = 0; i < ntr; i++) {
		int q = tr[i].snap_id >= 5000;
		isq4 += q;
		bad += tr[i].split != 0;
		if (q) famn[tr[i].family % 64]++;
	}
	for (size_t i = 0; i < z.ntr; i++) {
		if (z.tr[i].snap_id >= 5000 && z.tr[i].split == 0) pool_fam[z.tr[i].family % 64] = 1;
	}
	CHECK(isq4 >= 32 && bad == 0);
	// the water-filled quota reaches every Q4 family of the pool
	int in_batch = 0, in_pool = 0;
	for (int f = 0; f < 64; f++) in_batch += famn[f] > 0, in_pool += pool_fam[f];
	if (!(in_pool >= 4 && in_batch == in_pool))
		fprintf(stderr, "q4 families: pool %d batch %d\n", in_pool, in_batch);
	CHECK(in_pool >= 4 && in_batch == in_pool);
	size_t nrel = 0;
	for (size_t i = 0; i < nva; i++)
		nrel += (size_t) dm_family_is_release(va[i].family) + (va[i].split != 1);
	CHECK(nva > 0 && nrel == 0);
	// the epoch carries the Q4 stratum of the promotion batch and the release check the Q4 release
	// samples
	char* lj = slurp(root, "keep/discovery/last.json");
	CHECK(lj && strstr(lj, "\"val_q4\":{\"samples\":") && !strstr(lj, "\"val_q4\":{\"samples\":0"));
	CHECK(lj && strstr(lj, "\"weighting\"") == NULL);
	free(lj);
	CHECK(valid_json(root, "keep/discovery/last.json", NULL));
	dm_catalog_entry ent;
	memset(&ent, 0, sizeof ent);
	dm_dsl_parse("w4 x1 x1 + x2 -", &ent.d, NULL);
	ent.v.pages_won = ent.v.pages_ok = 10;
	ent.gain_val = 4321;
	char cp[800];
	snprintf(cp, sizeof cp, "%s/keep/catalog.json", root);
	CHECK(dm_catalog_write(cp, &ent, 1, 1, &e) == DM_OK);
	CHECK(dm_discovery_release_check(root, 0, &e) == DM_OK);
	char* rj = slurp(root, "keep/discovery/release-0001.json");
	CHECK(
		rj && strstr(rj, "\"release_q4_samples\":") && !strstr(rj, "\"release_q4_samples\":0,") &&
		strstr(rj, "\"gain_release_q4\":") && strstr(rj, "\"wins_release_q4\":")
	);
	free(rj);

	// fewer Q4 samples than the half: all of them, then the uniform fill
	dm_discovery_internal_reset();
	dm_pool_q4_write(root, q4ids, 10, &e);
	size_t listed_train = 0;
	for (size_t i = 0; i < z.ntr; i++) {
		for (int k = 0; k < 10; k++)
			listed_train += z.tr[i].snap_id == q4ids[k] && z.tr[i].split == 0;
	}
	CHECK(dm_discovery_tick(root, 0, &e) == DM_OK);
	dm_discovery_internal_batch(0, &tr, &ntr, &va, &nva, &nq4);
	CHECK(ntr == 64 && nq4 == listed_train && listed_train >= 8);
	// without a list the batch is uniform, as before
	dm_discovery_internal_reset();
	dm_pool_q4_write(root, NULL, 0, &e);
	CHECK(dm_discovery_tick(root, 0, &e) == DM_OK);
	dm_discovery_internal_batch(0, &tr, &ntr, &va, &nva, &nq4);
	CHECK(ntr == 64 && nq4 == 0);
	dm_discovery_internal_reset();
	dm_discovery_internal_batches(0, 0);
	dm_discovery_internal_small(0);
	free_set(&z);
}

// #endregion

// #region rules

static dm_pool_page pg_make(uint32_t family, int B, int bytes_R, double t_inc, double t_new) {
	return (dm_pool_page){family, B, bytes_R, 1.0f, t_inc, t_new, 1};
}

// 40 won pages in 4 families, 1,000 ns against 100 ns
static void good_pages(dm_pool_page* pg, size_t n) {
	for (size_t i = 0; i < n; i++) pg[i] = pg_make((uint32_t) (i % 4), 2000, 1500, 1000, 100);
}

static void test_rules(void) {
	dm_pool_page pg[64];
	dm_pool_verdict v;
	dm_pool_rules ra = {DM_POOL_ACCESS, 20, 6, DM_POOL_ACCESS_MIN_PROMO};
	good_pages(pg, 40);
	CHECK(dm_pool_judge(pg, 40, &ra, &v) == DM_OK);
	CHECK(v.promotable && v.evaluable && !v.failed_clause && v.won == 40 && v.won_families == 4);
	CHECK(v.net_bytes == 40 * 500 - (20 + DM_POOL_PER_PRED_B + DM_POOL_RESTART_B));
	CHECK(v.ns_inc == 1000 && v.ns_new == 100 && v.ns_saving > 0.89 && v.ns_saving < 0.91);

	// each clause fails alone and the program is rejected; the others still hold
	dm_pool_rules big = ra;
	big.program_bytes = 40 * 500;
	dm_pool_judge(pg, 40, &big, &v);
	CHECK(!v.promotable && v.failed_clause == 1 && v.failed_mask == (1u << 1));
	good_pages(pg, 40);
	for (int i = 0; i < 40; i++) pg[i].t_new = 980;
	dm_pool_judge(pg, 40, &ra, &v);
	CHECK(!v.promotable && v.failed_clause == 2 && v.failed_mask == (1u << 2));
	good_pages(pg, 29);
	dm_pool_judge(pg, 29, &ra, &v);
	CHECK(!v.promotable && v.failed_clause == 3 && v.won == 29 && v.failed_mask == (1u << 3));
	good_pages(pg, 40);
	for (int i = 0; i < 40; i++) pg[i].family = (uint32_t) (i % 2);
	dm_pool_judge(pg, 40, &ra, &v);
	CHECK(!v.promotable && v.failed_clause == 3 && v.won_families == 2);
	good_pages(pg, 40);
	pg[7].trip_ok = 0;
	dm_pool_judge(pg, 40, &ra, &v);
	CHECK(!v.promotable && v.failed_clause == 5 && v.trip_fail == 1 && v.failed_mask == (1u << 5));
	// a page that does not win is never judged on its round trip
	good_pages(pg, 40);
	pg[7].bytes_R = 2500;
	pg[7].trip_ok = 0;
	dm_pool_judge(pg, 40, &ra, &v);
	CHECK(v.promotable && v.won == 39);

	// one promotion family: the numbers are reported, the program is not promotable, the reason
	// says why
	good_pages(pg, 40);
	dm_pool_rules one = ra;
	one.n_promo_families = 1;
	dm_pool_judge(pg, 40, &one, &v);
	CHECK(
		!v.evaluable && !v.promotable && !v.failed_clause && v.net_bytes > 0 &&
		strstr(v.reason, "n_promo_families 1")
	);
	one.n_promo_families = 5;
	dm_pool_judge(pg, 40, &one, &v);
	CHECK(v.evaluable && v.promotable);

	// pages that do not win count against the read-weighted ns of the access pool
	good_pages(pg, 60);
	for (int i = 0; i < 60; i++) {
		pg[i].family = (uint32_t) (i % 5);
		if (i % 2) pg[i].bytes_R = 2100;
	}
	dm_pool_judge(pg, 60, &ra, &v);
	CHECK(v.won == 30 && v.ns_saving > 0.44 && v.ns_saving < 0.46 && v.promotable);

	// mutation: 5% of the incumbent bytes, no pair slower than the incumbent, a positive mean
	// saving
	dm_pool_rules rm = {DM_POOL_MUTATION, 20, 8, DM_POOL_MIN_FAMILIES};
	for (size_t i = 0; i < 40; i++) pg[i] = pg_make((uint32_t) (i % 4), 2000, 1500, 5000, 1000);
	dm_pool_judge(pg, 40, &rm, &v);
	CHECK(v.promotable && v.slower_pairs == 0 && v.ns_saving > 0.79);
	pg[3].t_new = 5001;
	dm_pool_judge(pg, 40, &rm, &v);
	CHECK(!v.promotable && v.failed_clause == 2 && v.slower_pairs == 1);
	for (size_t i = 0; i < 40; i++) pg[i] = pg_make((uint32_t) (i % 4), 2000, 1950, 5000, 1000);
	dm_pool_judge(pg, 40, &rm, &v);
	CHECK(v.net_bytes > 0 && !v.promotable && v.failed_clause == 1);
	for (size_t i = 0; i < 40; i++) pg[i] = pg_make((uint32_t) (i % 4), 2000, 1500, 5000, 1000);
	pg[0].family = pg[4].family = pg[8].family = 0;
	for (size_t i = 0; i < 40; i++) pg[i].family = (uint32_t) (i % 2);
	dm_pool_judge(pg, 40, &rm, &v);
	CHECK(!v.promotable && v.failed_clause == 3);

	// release families: one that fails alone fails the program; a small family is not evaluated;
	// fewer than two release families are not evaluable
	dm_pool_page rg[120];
	dm_pool_release rel;
	for (int i = 0; i < 120; i++) rg[i] = pg_make((uint32_t) (i / 40), 2000, 1500, 1000, 100);
	dm_pool_judge_release(rg, 120, &ra, &rel);
	CHECK(
		rel.families == 3 && rel.evaluated == 3 && rel.holding == 3 && rel.evaluable && rel.holds
	);
	for (int i = 40; i < 80; i++) rg[i].bytes_R = 2100;
	dm_pool_judge_release(rg, 120, &ra, &rel);
	CHECK(rel.evaluated == 3 && rel.holding == 2 && !rel.holds);
	for (int i = 0; i < 120; i++) rg[i] = pg_make((uint32_t) (i / 40), 2000, 1500, 1000, 100);
	for (int i = 80; i < 120; i++) rg[i].t_new = 1000;
	dm_pool_judge_release(rg, 120, &ra, &rel);
	CHECK(rel.holding == 2 && !rel.holds);
	for (int i = 0; i < 120; i++)
		rg[i] = pg_make((uint32_t) (i < 100 ? 0 : 1), 2000, 1500, 1000, 100);
	dm_pool_judge_release(rg, 120, &ra, &rel);
	CHECK(
		rel.families == 2 && rel.evaluated == 1 && rel.holding == 1 && rel.evaluable && rel.holds
	);
	dm_pool_judge_release(rg, 100, &ra, &rel);
	CHECK(rel.families == 1 && !rel.evaluable);
}

// #endregion

// #region measurements

static void test_measure(void) {
	// a program that predicts the child from the parent wins on a parent-plus-delta pair set
	dm_sample* s = calloc(40, sizeof *s);
	float wt[40];
	dm_dsl p;
	char txt[96];
	dm_lab_planted_text(LAB_P_PARADD, 4, txt, sizeof txt);
	CHECK(dm_dsl_parse(txt, &p, NULL) == DM_OK);
	for (uint32_t i = 0; i < 40; i++) {
		dm_lab_gen(LAB_P_PARADD, 4, i, &s[i], NULL);
		s[i].family = i % 5;
		wt[i] = 1.0f;
	}
	dm_pool_page pg[40];
	dm_pool_meas m;
	CHECK(dm_pool_eval_mutation(&p, s, wt, 40, DM_POOL_R, pg, &m) == DM_OK);
	int won = 0, trip = 0;
	for (int i = 0; i < 40; i++) {
		won += pg[i].bytes_R < pg[i].B;
		trip += pg[i].trip_ok;
		CHECK(
			pg[i].bytes_R == dm_pool_restart_bytes(
								 &p, &(dm_dsl_ctx){NULL, s[i].parent, NULL, s[i].lag_c, s[i].lag_s},
								 s[i].cur, DM_POOL_R
							 )
		);
	}
	CHECK(won == 40 && trip == 40);
	CHECK(m.t_blockenc > 0 && m.timed == 40);
	for (int i = 0; i < 40; i++)
		CHECK(
			pg[i].t_inc > 0 &&
			pg[i].t_new ==
				dm_pool_touched_blocks(4, DM_POOL_R, s[i].cur, s[i].parent) * m.t_blockenc
		);

	// the same on the access side: the block decode time and the incumbent read time
	for (uint32_t i = 0; i < 40; i++) {
		s[i].best = i % 2 ? DM_P_ZSTD1 : DM_P_RAW;
		s[i].best_cost = 4000;
	}
	double tz = 0;
	dm_pool_zstd_ns(s, 40, &tz);
	CHECK(tz > 0);
	CHECK(dm_pool_eval_access(&p, s, wt, 40, DM_POOL_R, tz, pg, &m) == DM_OK);
	CHECK(
		m.t_prog > 0 && m.timed == 40 && pg[0].t_inc == DM_POOL_NS_NATIVE && pg[1].t_inc == tz &&
		pg[2].t_new == m.t_prog
	);
	free(s);

	// touched blocks: a byte in block 0 and one in block 5 (w1), and a word spanning nothing else
	dm_sample* a = calloc(1, sizeof *a);
	memset(a->cur, 7, DM_PAGE);
	memset(a->parent, 7, DM_PAGE);
	CHECK(dm_pool_touched_blocks(1, 64, a->cur, a->parent) == 0);
	a->cur[10] = 9;
	a->cur[5 * 64 + 63] = 9;
	CHECK(dm_pool_touched_blocks(1, 64, a->cur, a->parent) == 2);
	CHECK(dm_pool_touched_blocks(4, 64, a->cur, a->parent) == 2);
	CHECK(dm_pool_touched_blocks(1, 4096, a->cur, a->parent) == 1);

	// amplification: a lag-1 program turns one changed byte into two changed residuals
	dm_dsl q;
	dm_dsl_parse("w1 x1", &q, NULL);
	for (int i = 0; i < (int) DM_PAGE; i++)
		a->parent[i] = (uint8_t) (i * 3), a->cur[i] = a->parent[i];
	a->cur[100] = (uint8_t) (a->parent[100] + 41);
	a->has_parent = 1;
	CHECK(dm_pool_amplification(&q, a, 1) == 2.0);
	dm_dsl q2;
	dm_dsl_parse("w1 p", &q2, NULL);
	CHECK(dm_pool_amplification(&q2, a, 1) == 1.0);
	memcpy(a->cur, a->parent, DM_PAGE);
	CHECK(dm_pool_amplification(&q, a, 1) == 0);
	free(a);
}

// #endregion

// #region builders

static dm_mem make_mem(uint32_t pages) {
	dm_mem m;
	dm_mem_init(&m, (uint64_t) pages * DM_PAGE);
	return m;
}

static void fill_ramp(uint8_t* pg, uint32_t salt) {
	for (int i = 0; i < 1024; i++) {
		uint32_t v = 0x10000u * salt + (uint32_t) i * 3u + (uint32_t) (xs() & 1);
		memcpy(pg + 4 * i, &v, 4);
	}
}

static void fill_noise(uint8_t* pg) {
	for (int i = 0; i < (int) DM_PAGE; i += 8) {
		uint64_t v = xs();
		memcpy(pg + i, &v, 8);
	}
}

// 64 pages: zero, constant, ramp, noise in turn
static void fill_snapshot(dm_mem* m, uint32_t salt) {
	for (uint32_t p = 0; p < m->npages; p++) {
		if (p % 4 == 0) continue;
		uint8_t* pg = dm_mem_page_rw(m, p);
		if (p % 4 == 1)
			memset(pg, 0x41, DM_PAGE);
		else if (p % 4 == 2)
			fill_ramp(pg, salt + p);
		else
			fill_noise(pg);
	}
}

static int read_pool(const char* dir, dm_sample** s, float** w, size_t* n) {
	char p[1100];
	snprintf(p, sizeof p, "%s/pool.bin", dir);
	dm_buf b = {0}, wb = {0};
	if (dm_read_file(p, &b, (size_t) -1 >> 2, NULL)) return -1;
	snprintf(p, sizeof p, "%s/weights.f32", dir);
	if (dm_read_file(p, &wb, (size_t) -1 >> 2, NULL)) return -1;
	*n = b.n / sizeof(dm_sample);
	*s = (dm_sample*) b.p;
	*w = (float*) wb.p;
	return wb.n == *n * 4 ? 0 : -2;
}

static void test_builders(const char* dir) {
	char adir[800];
	snprintf(adir, sizeof adir, "%s/build-access", dir);
	dm_error e = {0};
	dm_mem a = make_mem(64), b = make_mem(64);
	fill_snapshot(&a, 1);
	fill_snapshot(&b, 2);
	uint64_t ra[64] = {0}, rb[64] = {0};
	for (int p = 0; p < 64; p++) {
		ra[p] = p % 4 == 2 || p % 4 == 3 ? 100 + (uint64_t) p : p % 4 == 1 ? 50 : 0;
		rb[p] = p < 20 && (p % 4 == 2 || p % 4 == 3) ? 100 + (uint64_t) p : 0;
	}
	// family cap 20: workload 1 has 32 eligible pages, workload 2 has 10, so 10 and 10 are kept
	dm_pool_build* bd = dm_pool_build_new(DM_POOL_ACCESS, adir, 20, &e);
	CHECK(bd != NULL);
	dm_pool_snap s1 = {
		.cur = &a,
		.bin_id = 1,
		.snap_id = 11,
		.family = 7,
		.workload = 1,
		.split = 0,
		.reads = ra,
		.nreads = 64,
		.hot_frac = 1.0
	};
	dm_pool_snap s2 = {
		.cur = &b,
		.bin_id = 2,
		.snap_id = 22,
		.family = 7,
		.workload = 2,
		.split = 0,
		.reads = rb,
		.nreads = 64,
		.hot_frac = 1.0
	};
	CHECK(dm_pool_build_add(bd, &s1, &e) == DM_OK);
	CHECK(dm_pool_build_staged(bd) == 32);
	CHECK(dm_pool_build_add(bd, &s2, &e) == DM_OK && dm_pool_build_staged(bd) == 42);
	// the frozen test split is skipped without a read
	dm_pool_snap st = s1;
	st.split = 2;
	st.snap_id = 33;
	CHECK(dm_pool_build_add(bd, &st, &e) == DM_OK && dm_pool_build_staged(bd) == 42);
	size_t kept = 0;
	CHECK(dm_pool_build_finish(bd, &kept, &e) == DM_OK && kept == 20);
	dm_pool_build_free(bd);
	dm_sample* ps;
	float* pw;
	size_t pn;
	CHECK(read_pool(adir, &ps, &pw, &pn) == 0 && pn == 20);
	double sum1 = 0, sum2 = 0;
	uint32_t hot1_min = 1000;
	int bad = 0;
	for (size_t i = 0; i < pn; i++) {
		const dm_sample* x = &ps[i];
		bad += x->split != 0 || x->family != 7 || !(x->page % 4 == 2 || x->page % 4 == 3);
		dm_codec_ctx cc;
		memset(&cc, 0, sizeof cc);
		int zc = dm_codec_cost(DM_P_ZSTD1, x->cur, &cc);
		if (x->page % 4 == 2)
			bad += !(x->best == DM_P_ZSTD1 && x->best_cost == zc);
		else
			bad += !(x->best_cost <= 4100 && (x->best == DM_P_RAW || x->best == DM_P_ZSTD1));
		if (x->snap_id == 11) {
			sum1 += pw[i];
			if (x->page < hot1_min) hot1_min = x->page;
		}
		else if (x->snap_id == 22) {
			sum2 += pw[i];
		}
		else {
			bad++;
		}
	}
	CHECK(bad == 0 && sum1 > 0.9999 && sum1 < 1.0001 && sum2 > 0.9999 && sum2 < 1.0001);
	// the hottest pages of the workload with 32 eligible ones stay: reads are 100 + page, so pages
	// 40 and up
	CHECK(hot1_min >= 44);
	free(ps);
	free(pw);
	char jp[900];
	snprintf(jp, sizeof jp, "%s/pool.json", adir);
	dm_buf jb = {0};
	CHECK(dm_read_file(jp, &jb, 1u << 16, NULL) == DM_OK);
	dm_buf_put(&jb, "", 1);
	CHECK(
		strstr((char*) jb.p, "\"kind\":\"access\"") && strstr((char*) jb.p, "\"samples\":20") &&
		strstr((char*) jb.p, "\"signature\":\"")
	);
	dm_buf_free(&jb);
	char fmtp[900];
	snprintf(fmtp, sizeof fmtp, "%s/pool.fmt", adir);
	CHECK(access(fmtp, F_OK) == 0);
	// the pool reads back with its counts
	float* w2;
	uint8_t* sp;
	uint32_t* fm;
	dm_pool_info in;
	CHECK(dm_pool_open(adir, &w2, &sp, &fm, &in, &e) == DM_OK);
	CHECK(
		in.n == 20 && in.train == 20 && in.promo == 0 && in.train_families == 1 &&
		strlen(in.signature) == 64
	);
	free(w2), free(sp), free(fm);
	CHECK(dm_pool_open("/nonexistent-dir", &w2, &sp, &fm, &in, &e) == 1);

	// a tighter hot set keeps fewer pages: half of the reads need the hottest pages only
	snprintf(adir, sizeof adir, "%s/build-access-hot", dir);
	bd = dm_pool_build_new(DM_POOL_ACCESS, adir, 1000, &e);
	s1.hot_frac = 0.5;
	CHECK(dm_pool_build_add(bd, &s1, &e) == DM_OK);
	size_t staged_half = dm_pool_build_staged(bd);
	CHECK(staged_half > 0 && staged_half < 32);
	dm_pool_build_free(bd);

	// mutation pairs: the child differs from the parent in few bytes on some pages
	dm_mem par = make_mem(64), cur = make_mem(64);
	for (uint32_t p = 0; p < 64; p++) {
		uint8_t *pp = dm_mem_page_rw(&par, p), *pc = dm_mem_page_rw(&cur, p);
		fill_ramp(pp, 3 + p);
		memcpy(pc, pp, DM_PAGE);
		if (p % 2 == 0) {
			for (int k = 0; k < (int) (1 + p % 7); k++) pc[(size_t) k * 37 + p] ^= 0x55;
		}
	}
	float rate[64];
	for (int p = 0; p < 64; p++) rate[p] = p < 48 ? 0.25f + (float) p / 100.0f : 0;
	snprintf(adir, sizeof adir, "%s/build-mutation", dir);
	bd = dm_pool_build_new(DM_POOL_MUTATION, adir, 3000, &e);
	dm_pool_snap sm = {
		.cur = &cur,
		.parent = &par,
		.bin_id = 5,
		.snap_id = 55,
		.family = 9,
		.workload = 5,
		.split = 1,
		.rate = rate,
		.nrate = 64
	};
	CHECK(dm_pool_build_add(bd, &sm, &e) == DM_OK);
	CHECK(dm_pool_build_finish(bd, &kept, &e) == DM_OK);
	dm_pool_build_free(bd);
	CHECK(read_pool(adir, &ps, &pw, &pn) == 0 && pn > 10 && pn <= 24);
	bad = 0;
	double wsum = 0;
	for (size_t i = 0; i < pn; i++) {
		const dm_sample* x = &ps[i];
		const uint8_t *pp = dm_mem_page(&par, x->page), *pc = dm_mem_page(&cur, x->page);
		int diff = 0;
		for (int k = 0; k < (int) DM_PAGE; k++) diff += pp[k] != pc[k];
		bad += !x->has_parent || memcmp(x->parent, pp, DM_PAGE) || memcmp(x->cur, pc, DM_PAGE) ||
			   diff < 1 || diff > 7 || x->page % 2 != 0 || x->page >= 48 || x->split != 1;
		wsum += pw[i];
	}
	// pages without a change or without a rate are absent; the weights of the workload sum to 1
	CHECK(bad == 0 && wsum > 0.9999 && wsum < 1.0001);
	free(ps);
	free(pw);

	// an interrupted build resumed from its synced count matches one built in a single pass, and
	// samples staged after the sync are dropped
	{
		char d1[700], d2[700];
		snprintf(d1, sizeof d1, "%s/build-once", dir);
		snprintf(d2, sizeof d2, "%s/build-resumed", dir);
		dm_pool_snap sm2 = sm;
		sm2.snap_id = 56, sm2.bin_id = 6, sm2.family = 10, sm2.workload = 6;
		dm_pool_build* b1 = dm_pool_build_new(DM_POOL_MUTATION, d1, 3000, &e);
		CHECK(
			b1 && dm_pool_build_add(b1, &sm, &e) == DM_OK &&
			dm_pool_build_add(b1, &sm2, &e) == DM_OK
		);
		size_t k1 = 0, k2 = 0, n = 0, src = 0;
		CHECK(dm_pool_build_finish(b1, &k1, &e) == DM_OK);
		dm_pool_build_free(b1);
		dm_pool_build* b2 = dm_pool_build_new(DM_POOL_MUTATION, d2, 3000, &e);
		CHECK(
			b2 && dm_pool_build_add(b2, &sm, &e) == DM_OK &&
			dm_pool_build_sync(b2, &n, &src) == DM_OK
		);
		CHECK(n > 0 && src == 1 && dm_pool_build_add(b2, &sm2, &e) == DM_OK);
		dm_pool_build_free(b2);
		b2 = dm_pool_build_open(DM_POOL_MUTATION, d2, 3000, n, src, &e);
		CHECK(b2 && dm_pool_build_staged(b2) == n);
		CHECK(
			b2 && dm_pool_build_add(b2, &sm2, &e) == DM_OK &&
			dm_pool_build_finish(b2, &k2, &e) == DM_OK
		);
		dm_pool_build_free(b2);
		CHECK(k1 == k2 && k1 > 0);
		dm_sample *s1 = NULL, *s2 = NULL;
		float *w1 = NULL, *w2b = NULL;
		size_t n1 = 0, n2 = 0;
		CHECK(read_pool(d1, &s1, &w1, &n1) == 0 && read_pool(d2, &s2, &w2b, &n2) == 0 && n1 == n2);
		CHECK(n1 == n2 && s1 && s2 && !memcmp(s1, s2, n1 * sizeof *s1));
		free(s1), free(s2), free(w1), free(w2b);
		// a count larger than what was staged refuses
		CHECK(dm_pool_build_open(DM_POOL_MUTATION, d2, 3000, 1u << 30, 0, &e) == NULL);
	}
	dm_pool_info mi;
	CHECK(
		dm_pool_open(adir, &w2, &sp, &fm, &mi, &e) == DM_OK && mi.train == 0 &&
		mi.promo + mi.release == pn
	);
	free(w2), free(sp), free(fm);

	// change rates over a chain count the boundaries a page changed at
	uint16_t chg[8] = {0};
	dm_row rows[4];
	memset(rows, 0, sizeof rows);
	rows[0] = (dm_row){.page = 1, .changed = 5};
	rows[1] = (dm_row){.page = 2, .changed = 0};
	rows[2] = (dm_row){.page = 3, .changed = 0xFFFF};
	rows[3] = (dm_row){.page = 9, .changed = 5};
	dm_pool_rates_add(chg, 8, rows, 4);
	dm_pool_rates_add(chg, 8, rows, 4);
	CHECK(chg[1] == 2 && chg[2] == 0 && chg[3] == 0);
	dm_mem_free(&a), dm_mem_free(&b), dm_mem_free(&par), dm_mem_free(&cur);
}

// #endregion

// #region turns

static void test_turn_accounting(void) {
	// 1,000 turns of 60 s with a fake clock: counts follow the shares to within one turn
	double credit[3] = {0, 0, 0};
	int share[3] = {50, 30, 20}, el[3] = {1, 1, 1}, cnt[3] = {0, 0, 0};
	for (int i = 0; i < 1000; i++) {
		int p = dm_turn_pick(credit, el, 3);
		cnt[p]++;
		dm_turn_account(credit, share, el, 3, p, 60);
	}
	CHECK(abs(cnt[0] - 500) <= 1 && abs(cnt[1] - 300) <= 1 && abs(cnt[2] - 200) <= 1);
	CHECK(credit[0] + credit[1] + credit[2] < 1e-6 && credit[0] + credit[1] + credit[2] > -1e-6);
	// an ineligible pool earns nothing and its share goes to the others
	double c2[3] = {0, 0, 0};
	int el2[3] = {1, 0, 1}, k2[3] = {0, 0, 0};
	for (int i = 0; i < 1000; i++) {
		int p = dm_turn_pick(c2, el2, 3);
		k2[p]++;
		dm_turn_account(c2, share, el2, 3, p, 60);
	}
	CHECK(k2[1] == 0 && abs(k2[0] - 714) <= 1 && abs(k2[2] - 286) <= 1 && c2[1] == 0);
	// time that nobody accounts, such as a lab run, earns no credit: the state only moves by dt
	double c3[3] = {1, 2, 3};
	dm_turn_account(c3, share, el, 3, -1, 0);
	CHECK(c3[0] == 1 && c3[1] == 2 && c3[2] == 3);
	int none[3] = {0, 0, 0};
	CHECK(dm_turn_pick(c3, none, 3) == -1);
	// equal shares of zero fall back to equal earning
	int zero[3] = {0, 0, 0};
	double c4[3] = {0, 0, 0};
	dm_turn_account(c4, zero, el, 3, 0, 30);
	CHECK(c4[1] == 10 && c4[2] == 10 && c4[0] == -20);
}

static void cfg_for_test(dm_search_cfg* c) {
	dm_search_cfg_defaults(c);
	c->use_gpu = 1;
	c->probe = 32;
	c->prefilter = 12;
	c->enum_max = 3;
	c->beam = 128;
	c->children = 128;
	c->lag_start = 4;
	c->lag_max = 8;
	c->widths = 1 | 4;
	c->seed = 5;
}

// the lab replaces the live search's GPU slots and frees the context; the live search must not lose
// the GPU
static void test_gpu_regression(void) {
	static const int ARCH[] = {LAB_RANDOM, LAB_GRADIENT, LAB_P_PARADD, LAB_P_XOR};
	sset z = make_set(ARCH, 4, 21, 40);
	sset lz = make_set(ARCH, 4, 22, 40);
	dm_search_cfg c;
	cfg_for_test(&c);
	dm_search_order_probe(z.tr, z.ntr, c.probe, c.seed);
	memset(&G, 0, sizeof G);
	dm_search* res = dm_search_new(&c, z.tr, z.ntr);
	CHECK(res && dm_search_gpu_active(res) && dm_search_gpu_owner(res));
	CHECK(dm_search_step(res, 0) == DM_OK && G.fails == 0);
	// the stand-in for a lab run: a second search takes the slots, then frees the context
	dm_search* lab = dm_search_new(&c, lz.tr, lz.ntr);
	CHECK(lab && dm_search_gpu_owner(lab) && !dm_search_gpu_owner(res));
	dm_search_free(lab);
	CHECK(!G.ready);
	size_t before = G.nlog;
	for (int i = 0; i < 6; i++) CHECK(dm_search_step(res, 0) == DM_OK);
	CHECK(G.fails == 0 && dm_search_gpu_active(res) && dm_search_gpu_owner(res) && G.ready);
	int own = 1;
	for (size_t i = before; i < G.nlog; i++) own &= G.log[i] == z.tr;
	CHECK(G.nlog > before && own);
	// freeing a search that does not own the slots leaves the owner's context alone
	dm_search* other = dm_search_new(&c, lz.tr, lz.ntr);
	CHECK(dm_search_gpu_owner(other));
	CHECK(
		dm_search_step(res, 0) == DM_OK && dm_search_gpu_owner(res) && !dm_search_gpu_owner(other)
	);
	dm_search_free(other);
	CHECK(G.ready && dm_search_gpu_owner(res) && dm_search_step(res, 0) == DM_OK && G.fails == 0);
	dm_search_free(res);
	CHECK(!G.ready);
	free_set(&z);
	free_set(&lz);
}

static int valid_json(const char* root, const char* rel, double* epoch) {
	char* b = slurp(root, rel);
	if (!b) return 0;
	cJSON* j = cJSON_Parse(b);
	int ok = j != NULL;
	cJSON* ep = j ? cJSON_GetObjectItemCaseSensitive(j, "epoch") : NULL;
	if (epoch) *epoch = cJSON_IsNumber(ep) ? ep->valuedouble : -1;
	cJSON_Delete(j);
	free(b);
	return ok;
}

static void test_turns(const char* dir) {
	char root[700];
	snprintf(root, sizeof root, "%s/turns", dir);
	dm_mkdir_p(root, NULL);
	static const int RES[] = {LAB_RANDOM, LAB_GRADIENT, LAB_RECORDS, LAB_P_AVG2D};
	static const int ACC[] = {LAB_GRADIENT, LAB_RECORDS, LAB_P_AVG2D, LAB_P_XOR};
	static const int MUT[] = {LAB_P_PARADD, LAB_P_PARGRAD, LAB_P_MODPAR, LAB_RANDOM};
	sset rs = make_set(RES, 4, 31, 60), as = make_set(ACC, 4, 32, 60),
		 ms = make_set(MUT, 4, 33, 60);
	write_samples(root, "keep/samples/pool.bin", rs.tr, rs.ntr, rs.va, rs.nva);
	write_pool_dir(root, "access", &as, SIG_A);
	write_pool_dir(root, "mutation", &ms, SIG_A);
	dm_error e = {0};
	dm_discovery_internal_reset();
	dm_discovery_internal_knobs(0.3, 0, 1e9, 0.05);
	dm_discovery_internal_batches(0, 0);
	dm_discovery_internal_small(1);
	dm_discovery_set_shares(50, 30, 20);
	memset(&G, 0, sizeof G);
	CHECK(dm_discovery_turn(NULL, &e) == DM_EINVAL);
	const dm_sample *tr, *va;
	size_t ntr, nva, nq4;
	double credit, own_s;
	uint64_t turns[3] = {0, 0, 0}, epoch;
	static const int SLOT[3] = {0, 2, 3};
	int steps[3] = {0, 0, 0};
	double wall = 0;
	for (int turn = 0; turn < 12; turn++) {
		uint64_t before[3];
		for (int i = 0; i < 3; i++)
			dm_discovery_internal_stats(SLOT[i], &credit, &own_s, &before[i], &epoch);
		size_t l0 = G.nlog;
		struct timespec ta, tb;
		clock_gettime(CLOCK_MONOTONIC, &ta);
		CHECK(dm_discovery_turn(root, &e) == DM_OK);
		clock_gettime(CLOCK_MONOTONIC, &tb);
		wall += (double) (tb.tv_sec - ta.tv_sec) + (double) (tb.tv_nsec - ta.tv_nsec) * 1e-9;
		if (getenv("DM_TEST_VERBOSE"))
			fprintf(
				stderr, "turn %d %.2f s\n", turn,
				(double) (tb.tv_sec - ta.tv_sec) + (double) (tb.tv_nsec - ta.tv_nsec) * 1e-9
			);
		int who = -1;
		for (int i = 0; i < 3; i++) {
			dm_discovery_internal_stats(SLOT[i], &credit, &own_s, &turns[i], &epoch);
			if (turns[i] != before[i]) who = i;
		}
		CHECK(who >= 0);
		if (who < 0) break;
		steps[who]++;
		// every screen of the turn ran against the stepping search's own samples
		dm_discovery_internal_batch(SLOT[who], &tr, &ntr, &va, &nva, &nq4);
		int mine = G.nlog > l0;
		for (size_t i = l0; i < G.nlog; i++) mine &= G.log[i] == tr;
		CHECK(mine);
		// and the others do not hold the slots while it runs
		for (int i = 0; i < 3; i++) {
			if (i != who && dm_discovery_internal_search(SLOT[i]))
				CHECK(!dm_search_gpu_owner(dm_discovery_internal_search(SLOT[i])));
		}
	}
	CHECK(G.fails == 0 && steps[0] >= 3 && steps[1] >= 1 && steps[2] >= 1 && steps[0] >= steps[2]);
	// credit is earned by step time only: the epoch work, the setups and the waits inside a turn
	// are not counted
	double sum_own = 0;
	for (int i = 0; i < 3; i++) {
		dm_discovery_internal_stats(SLOT[i], &credit, &own_s, &turns[i], &epoch);
		sum_own += own_s;
	}
	CHECK(sum_own > 0.5 && sum_own < wall - 0.2);

	// epoch files: the residual keeps its schema, the pools add theirs, and nobody writes the
	// catalog
	double ep;
	CHECK(valid_json(root, "keep/discovery/last.json", &ep) && ep >= 1);
	CHECK(valid_json(root, "keep/discovery/access/last.json", &ep) && ep >= 1);
	CHECK(valid_json(root, "keep/discovery/mutation/last.json", &ep) && ep >= 1);
	CHECK(valid_json(root, "keep/discovery/access/candidates.json", NULL));
	CHECK(valid_json(root, "keep/discovery/mutation/candidates.json", NULL));
	CHECK(
		!exists(root, "keep/catalog.json") && !exists(root, "keep/discovery/access/catalog.json") &&
		!exists(root, "keep/discovery/mutation/catalog.json")
	);
	char* aj = slurp(root, "keep/discovery/access/last.json");
	CHECK(
		aj && strstr(aj, "\"pool\":\"access\"") && strstr(aj, "\"n_promo_families\":") &&
		strstr(aj, "\"rank_corr\":") && strstr(aj, "\"attach_ms\":") &&
		strstr(aj, "\"promotable\":0") && strstr(aj, "\"credit\":") && strstr(aj, "\"share\":30") &&
		strstr(aj, "\"failed_clause\":") && strstr(aj, "\"weighting\":\"aes\"")
	);
	free(aj);
	char* mj = slurp(root, "keep/discovery/mutation/last.json");
	CHECK(mj && strstr(mj, "\"pool\":\"mutation\"") && strstr(mj, "\"share\":20"));
	free(mj);
	char* rj = slurp(root, "keep/discovery/last.json");
	CHECK(
		rj && strstr(rj, "\"promotion_check\":{") && strstr(rj, "\"pool\":\"residual\"") &&
		strstr(rj, "\"share\":50")
	);
	free(rj);
	char* cj = slurp(root, "keep/discovery/access/candidates.json");
	CHECK(
		cj && strstr(cj, "\"promotable\":false") && strstr(cj, "\"evaluable\":0") &&
		strstr(cj, "\"n_promo_families\":")
	);
	free(cj);
	char* sj = slurp(root, "keep/discovery/access/state.json");
	CHECK(sj && strstr(sj, SIG_A) && strstr(sj, "\"seed_elapsed_s\":"));
	free(sj);

	// three checkpoints, three paths; suspend frees every search and writes each one
	char s0[65], s1[65], s2[65];
	CHECK(dm_discovery_suspend(&e) == DM_OK);
	CHECK(
		exists(root, "keep/discovery/ckpt.bin") && exists(root, "keep/discovery/access/ckpt.bin") &&
		exists(root, "keep/discovery/mutation/ckpt.bin")
	);
	for (int i = 0; i < 4; i++) CHECK(!dm_discovery_internal_batch(i, &tr, &ntr, &va, &nva, &nq4));
	CHECK(!G.ready);
	file_sha(root, "keep/discovery/ckpt.bin", s0);
	file_sha(root, "keep/discovery/access/ckpt.bin", s1);
	file_sha(root, "keep/discovery/mutation/ckpt.bin", s2);
	CHECK(strcmp(s0, s1) && strcmp(s1, s2) && strcmp(s0, s2));
	// only the access search runs: the other two checkpoints keep their bytes
	dm_discovery_set_shares(0, 100, 0);
	CHECK(dm_discovery_turn(root, &e) == DM_OK);
	dm_discovery_internal_stats(2, &credit, &own_s, &turns[1], &epoch);
	CHECK(
		turns[1] == 1 && !dm_discovery_internal_batch(0, &tr, &ntr, &va, &nva, &nq4) &&
		!dm_discovery_internal_batch(3, &tr, &ntr, &va, &nva, &nq4)
	);
	dm_discovery_internal_stats(2, &credit, &own_s, &turns[1], &epoch);
	char t0[65], t2[65], t1[65];
	file_sha(root, "keep/discovery/ckpt.bin", t0);
	file_sha(root, "keep/discovery/mutation/ckpt.bin", t2);
	CHECK(!strcmp(s0, t0) && !strcmp(s2, t2));
	CHECK(dm_discovery_suspend(&e) == DM_OK);
	file_sha(root, "keep/discovery/access/ckpt.bin", t1);
	// the access search resumed and kept working, so its own file moved
	CHECK(strcmp(s1, t1) != 0);
	// state.json carries the epoch on, and the epoch counter continues after a resume
	char* s_before = slurp(root, "keep/discovery/access/state.json");
	double e1 = 0;
	valid_json(root, "keep/discovery/access/last.json", &e1);
	dm_discovery_set_shares(0, 100, 0);
	CHECK(dm_discovery_turn(root, &e) == DM_OK);
	double e2 = 0;
	valid_json(root, "keep/discovery/access/last.json", &e2);
	CHECK(e2 == e1 + 1);
	free(s_before);

	// a rebuilt pool (another signature) discards the population: the checkpoint is the seed again
	dm_discovery_internal_knobs(0.3, 1e9, 1e9, 0.05);
	CHECK(dm_discovery_suspend(&e) == DM_OK);
	char want[65];
	{
		char src[1100], dst[1100];
		snprintf(src, sizeof src, "%s/keep/discovery/ckpt.bin", root);
		snprintf(dst, sizeof dst, "%s/seedcopy.bin", dir);
		CHECK(dm_search_seed_ckpt(src, dst, NULL, NULL, &e) == 1);
		int64_t wz;
		dm_sha256_file(dst, want, &wz, &e);
	}
	write_pool_dir(root, "access", &as, SIG_B);
	CHECK(dm_discovery_turn(root, &e) == DM_OK);
	file_sha(root, "keep/discovery/access/ckpt.bin", t1);
	CHECK(!strcmp(want, t1));
	char* sj2 = slurp(root, "keep/discovery/access/state.json");
	CHECK(sj2 && strstr(sj2, SIG_B));
	free(sj2);
	// with no residual checkpoint to seed from, a rebuilt pool starts empty and its stale
	// checkpoint goes
	dm_discovery_internal_reset();
	char root2[700];
	snprintf(root2, sizeof root2, "%s/turns2", dir);
	dm_mkdir_p(root2, NULL);
	write_pool_dir(root2, "access", &as, SIG_A);
	dm_discovery_set_shares(0, 100, 0);
	CHECK(dm_discovery_turn(root2, &e) == DM_OK);
	CHECK(dm_discovery_suspend(&e) == DM_OK && exists(root2, "keep/discovery/access/ckpt.bin"));
	write_pool_dir(root2, "access", &as, SIG_B);
	CHECK(dm_discovery_turn(root2, &e) == DM_OK);
	CHECK(!exists(root2, "keep/discovery/access/ckpt.bin"));
	char* sj3 = slurp(root2, "keep/discovery/access/state.json");
	CHECK(sj3 && strstr(sj3, SIG_B) && strstr(sj3, "\"seed_elapsed_s\":0.0"));
	free(sj3);
	dm_discovery_internal_reset();
	dm_discovery_set_shares(50, 30, 20);
	dm_discovery_internal_knobs(60, 600, 900, 5);
	dm_discovery_internal_small(0);
	free_set(&rs), free_set(&as), free_set(&ms);
}

static void test_seed(const char* dir) {
	static const int ARCH[] = {LAB_RANDOM, LAB_GRADIENT, LAB_P_PARADD, LAB_P_XOR};
	sset z = make_set(ARCH, 4, 41, 40);
	dm_search_cfg c;
	cfg_for_test(&c);
	c.use_gpu = 0;
	dm_search_order_probe(z.tr, z.ntr, c.probe, c.seed);
	dm_search* s = dm_search_new(&c, z.tr, z.ntr);
	for (int i = 0; i < 12; i++) dm_search_step(s, 0);
	char src[900], dst[900];
	snprintf(src, sizeof src, "%s/seed-src.bin", dir);
	snprintf(dst, sizeof dst, "%s/seed-dst.bin", dir);
	dm_error e;
	CHECK(dm_search_save(s, src, &e) == DM_OK);
	dm_search_free(s);
	// the source says the enumeration finished; the copy says it did not, and nothing else differs
	dm_buf a = {0}, b = {0};
	dm_read_file(src, &a, 1u << 26, NULL);
	uint64_t one = 1;
	memcpy(a.p + 72, &one, 8);
	dm_write_file(src, a.p, a.n, NULL);
	char h0[65], h1[65];
	int64_t sz;
	dm_sha256_file(src, h0, &sz, &e);
	double el = -1;
	uint64_t ev = 0;
	CHECK(dm_search_seed_ckpt(src, dst, &el, &ev, &e) == 1);
	dm_sha256_file(src, h1, &sz, &e);
	CHECK(!strcmp(h0, h1));
	CHECK(dm_read_file(dst, &b, 1u << 26, NULL) == DM_OK && a.n == b.n);
	size_t diff = 0, first = 0, last = 0;
	for (size_t i = 0; i < a.n && i < b.n; i++) {
		if (a.p[i] != b.p[i]) {
			if (!diff) first = i;
			last = i;
			diff++;
		}
	}
	CHECK(diff == 1 && first == 72 && last == 72 && b.p[72] == 0);
	CHECK(ev > 0 && el >= 0);
	dm_buf_free(&a);
	dm_buf_free(&b);
	// no source, or not a checkpoint: nothing is copied
	CHECK(dm_search_seed_ckpt("/nonexistent/ckpt.bin", dst, NULL, NULL, &e) == 0);
	snprintf(src, sizeof src, "%s/notackpt.bin", dir);
	dm_write_file(
		src,
		"hello world, this is not a checkpoint at all, padding padding padding padding padding", 82,
		NULL
	);
	CHECK(dm_search_seed_ckpt(src, dst, NULL, NULL, &e) == 0);
	free_set(&z);
}

// #endregion

// #region the database build

static void write_mem_file(const char* path, const dm_mem* m) {
	FILE* f = fopen(path, "wb");
	static const uint8_t zero[DM_PAGE];
	for (uint32_t p = 0; p < m->npages; p++) {
		const uint8_t* pg = dm_mem_page(m, p);
		fwrite(pg ? pg : zero, DM_PAGE, 1, f);
	}
	fclose(f);
}

static void write_rows_file(const char* root, int64_t id, const dm_mem* cur, const dm_mem* par) {
	char p[1100];
	snprintf(p, sizeof p, "%s/keep/rows/%lld.bin", root, (long long) id);
	FILE* f = fopen(p, "wb");
	uint32_t hdr[4] = {0x31574f52u, DM_SCHEMA, (uint32_t) sizeof(dm_row), cur->npages};
	fwrite("DMROWS01", 1, 8, f);
	fwrite(hdr, sizeof hdr, 1, f);
	for (uint32_t pg = 0; pg < cur->npages; pg++) {
		dm_row r;
		memset(&r, 0, sizeof r);
		r.page = pg;
		r.changed = 0xFFFF;
		if (par) {
			int d = 0;
			for (int k = 0; k < (int) DM_PAGE; k++)
				d += dm_mem_page(cur, pg)[k] != dm_mem_page(par, pg)[k];
			r.changed = (uint16_t) d;
		}
		fwrite(&r, sizeof r, 1, f);
	}
	fclose(f);
}

// a root with one Q4 workload: a chain of three snapshots, counters for the last, a module from the
// fixtures
static void test_build_from_db(void) {
	char base[300], tmpl[400];
	snprintf(base, sizeof base, "%s/pools/tmp", DM_TEST_PREFIX);
	dm_error e = {0};
	if (dm_mkdir_p(base, &e)) {
		fprintf(stderr, "mkdir: %s\n", e.msg);
		exit(2);
	}
	snprintf(tmpl, sizeof tmpl, "%s/t.XXXXXX", base);
	if (!mkdtemp(tmpl) || dm_root_init(tmpl, &e)) {
		fprintf(stderr, "root: %s\n", e.msg);
		exit(2);
	}
	const char* root = dm_root();
	if (getenv("DM_TEST_VERBOSE")) fprintf(stderr, "root %s\n", root);
	char p[1100], sha[65];
	dm_db* db = NULL;
	snprintf(p, sizeof p, "%s/state/engine.db", root);
	CHECK(dm_db_open(p, &db, &e) == DM_OK);
	dm_buf wasm = {0};
	CHECK(dm_read_file("tests/fixtures/fixture.wasm", &wasm, 0, &e) == DM_OK);
	dm_sha256_hex(wasm.p, wasm.n, sha);
	dm_bin_path(p, sizeof p, sha);
	char dirp[1100];
	snprintf(dirp, sizeof dirp, "%s", p);
	*strrchr(dirp, '/') = 0;
	dm_mkdir_p(dirp, NULL);
	dm_write_file(p, wasm.p, wasm.n, NULL);
	dm_db_run(
		db,
		"INSERT INTO binaries(id, sha256, size, family, split, domain, validation, q) VALUES"
		" (1,?,?,7,0,'x',0,4)",
		"sl", sha, (int64_t) wasm.n
	);
	dm_buf_free(&wasm);
	dm_db_run(
		db,
		"INSERT INTO workloads(id, adapter, size, profile, run_dyn, binary, ok, q) VALUES"
		" (1,'t','s',1,1,1,1,4)",
		""
	);
	dm_mem m[3];
	for (int i = 0; i < 3; i++) m[i] = make_mem(64);
	for (uint32_t pg = 0; pg < 64; pg++) {
		uint8_t* a = dm_mem_page_rw(&m[0], pg);
		if (pg % 4 == 3)
			fill_noise(a);
		else
			fill_ramp(a, 10 + pg);
		memcpy(dm_mem_page_rw(&m[1], pg), a, DM_PAGE);
		memcpy(dm_mem_page_rw(&m[2], pg), a, DM_PAGE);
		if (pg < 48 && pg % 2 == 0) dm_mem_page_rw(&m[1], pg)[5 + pg] ^= 0x33;
		memcpy(dm_mem_page_rw(&m[2], pg), dm_mem_page(&m[1], pg), DM_PAGE);
		if (pg < 48 && pg % 4 == 0) dm_mem_page_rw(&m[2], pg)[90 + pg] ^= 0x77;
	}
	char sp[3][1100];
	for (int i = 0; i < 3; i++) {
		snprintf(sp[i], sizeof sp[i], "%s/spool/snap/c%d.mem", root, i);
		write_mem_file(sp[i], &m[i]);
		dm_db_run(
			db,
			"INSERT INTO snapshots(id, binary, run_dyn, ladder, parent, path, status) VALUES"
			" (?,1,1,5,?,?,'priced')",
			"lls", (int64_t) (10 + i), (int64_t) (i ? 9 + i : 0), sp[i]
		);
		write_rows_file(root, 10 + i, &m[i], i ? &m[i - 1] : NULL);
	}
	char cd[1100], cf[1200];
	snprintf(cd, sizeof cd, "%s/keep/m13/counters/w1", root);
	dm_mkdir_p(cd, NULL);
	snprintf(cf, sizeof cf, "%s/0001-t-counters.bin", cd);
	uint64_t reads[64];
	for (int pg = 0; pg < 64; pg++)
		reads[pg] = pg % 4 >= 2 ? 100 + (uint64_t) pg : pg % 4 == 1 ? 50 : 0;
	FILE* cfp = fopen(cf, "wb");
	fwrite(reads, sizeof reads, 1, cfp);
	fclose(cfp);

	if (getenv("DM_TEST_VERBOSE")) fprintf(stderr, "db fixture ready\n");
	// the shares are settings of 0 to 100 with the design's defaults
	char sv[16];
	CHECK(dm_set_get(db, "disc_share_residual", sv, sizeof sv) == 0 && !strcmp(sv, "50"));
	CHECK(dm_set_get(db, "disc_share_access", sv, sizeof sv) == 0 && !strcmp(sv, "30"));
	CHECK(dm_set_get(db, "disc_share_mutation", sv, sizeof sv) == 0 && !strcmp(sv, "20"));
	CHECK(
		dm_set_put(db, "disc_share_access", "40", &e) == DM_OK &&
		dm_set_get(db, "disc_share_access", sv, sizeof sv) == 0 && !strcmp(sv, "40")
	);
	CHECK(
		dm_set_put(db, "disc_share_access", "101", &e) != DM_OK &&
		dm_set_put(db, "disc_share_mutation", "-1", &e) != DM_OK &&
		dm_set_put(db, "disc_share_residual", "half", &e) != DM_OK
	);
	CHECK(dm_pools_build(db, "bogus", &e) == DM_EINVAL);
	// a second build while one holds the lock is refused before it touches a staging file
	char lp[PATH_MAX + 32];
	snprintf(lp, sizeof lp, "%s/keep/discovery", root);
	CHECK(dm_mkdir_p(lp, NULL) == DM_OK);
	snprintf(lp, sizeof lp, "%s/keep/discovery/pools.lock", root);
	int held = open(lp, O_RDWR | O_CREAT, 0664);
	CHECK(held >= 0 && flock(held, LOCK_EX | LOCK_NB) == 0);
	CHECK(dm_pools_build(db, "all", &e) == DM_EREFUSE && strstr(e.msg, "pools.lock") != NULL);
	close(held);
	CHECK(dm_pools_build(db, "all", &e) == DM_OK);
	// a stopping daemon ends the mutation build without a cursor past the chain it was in, so the
	// next build stages that chain again instead of skipping its snapshots
	{
		char cur[1200];
		snprintf(cur, sizeof cur, "%s/keep/discovery/mutation/pool.cursor", root);
		dm_stop_flag = 1;
		CHECK(
			dm_pools_build(db, "mutation", &e) == DM_EREFUSE && strstr(e.msg, "stopping") != NULL
		);
		dm_stop_flag = 0;
		CHECK(access(cur, F_OK) != 0);
		CHECK(dm_pools_build(db, "mutation", &e) == DM_OK);
		CHECK(access(cur, F_OK) != 0);
	}
	uint32_t* ids;
	size_t nids;
	CHECK(dm_pool_q4_load(root, &ids, &nids) == 1 && nids == 3 && ids[0] == 10 && ids[2] == 12);
	free(ids);

	// access: the 48 pages of the last snapshot that carry reads and are neither zero nor constant
	char adir[1100], mdir[1100];
	snprintf(adir, sizeof adir, "%s/keep/discovery/access", root);
	snprintf(mdir, sizeof mdir, "%s/keep/discovery/mutation", root);
	float* w;
	uint8_t* sps;
	uint32_t* fm;
	dm_pool_info in;
	CHECK(dm_pool_open(adir, &w, &sps, &fm, &in, &e) == DM_OK);
	CHECK(in.n == 48 && in.train == 48 && in.train_families == 1);
	double ws = 0;
	for (size_t i = 0; i < in.n; i++) ws += w[i];
	CHECK(ws > 0.9999 && ws < 1.0001);
	free(w), free(sps), free(fm);
	dm_sample* as;
	float* aw;
	size_t an;
	CHECK(read_pool(adir, &as, &aw, &an) == 0 && an == 48);
	int bad = 0;
	for (size_t i = 0; i < an; i++)
		bad += as[i].snap_id != 12 || as[i].family != 7 || as[i].page % 4 == 0 || !as[i].has_parent;
	CHECK(bad == 0);
	free(as), free(aw);

	// a direct-access sidecar that plans the ramp pages (page % 4 == 2) at 100 bytes takes them
	// out: a random access form already beats the incumbent there
	{
		char sd[1100], sf[1200];
		snprintf(sd, sizeof sd, "%s/keep/m13/rows", root);
		dm_mkdir_p(sd, NULL);
		snprintf(sf, sizeof sf, "%s/12.bin", sd);
		dm_m13_rec recs[64];
		memset(recs, 0, sizeof recs);
		for (uint32_t pg = 0; pg < 64; pg++) {
			recs[pg].page = pg;
			for (int k = 0; k < DM_DA_N; k++) recs[pg].cost[k] = DM_PAGE + 4;
			if (pg % 4 == 2) recs[pg].cost[DM_DA_AFFINE] = 100;
		}
		uint32_t h[4] = {DM_M13_VERSION, (uint32_t) sizeof(dm_m13_rec), 64, 64};
		FILE* sfp = fopen(sf, "wb");
		fwrite("DMM13R01", 1, 8, sfp);
		fwrite(h, sizeof h, 1, sfp);
		fwrite(recs, sizeof recs, 1, sfp);
		fclose(sfp);
		CHECK(dm_pools_build(db, "access", &e) == DM_OK);
		CHECK(dm_pool_open(adir, &w, &sps, &fm, &in, &e) == DM_OK && in.n == 32);
		free(w), free(sps), free(fm);
		CHECK(read_pool(adir, &as, &aw, &an) == 0 && an == 32);
		bad = 0;
		for (size_t i = 0; i < an; i++) bad += as[i].page % 4 == 0 || as[i].page % 4 == 2;
		CHECK(bad == 0);
		free(as), free(aw);
	}

	// mutation: pages 0, 4, ... 44 changed at both boundaries; 12 pairs per snapshot, parents
	// attached
	CHECK(dm_pool_open(mdir, &w, &sps, &fm, &in, &e) == DM_OK && in.n == 24 && in.train == 24);
	free(w), free(sps), free(fm);
	dm_sample* ms;
	float* mw;
	size_t mn;
	CHECK(read_pool(mdir, &ms, &mw, &mn) == 0 && mn == 24);
	bad = 0;
	for (size_t i = 0; i < mn; i++) {
		const dm_mem* par = ms[i].snap_id == 11 ? &m[0] : &m[1];
		bad += !ms[i].has_parent || ms[i].page % 4 != 0 || ms[i].page >= 48 ||
			   memcmp(ms[i].parent, dm_mem_page(par, ms[i].page), DM_PAGE) ||
			   (ms[i].snap_id != 11 && ms[i].snap_id != 12);
	}
	CHECK(bad == 0);
	free(ms), free(mw);
	char cmd[1300];
	snprintf(cmd, sizeof cmd, "%s/keep/discovery/access/pool.stage.bin", root);
	CHECK(access(cmd, F_OK) != 0);
	// a pool search starts on what the build wrote
	dm_discovery_internal_reset();
	dm_discovery_internal_knobs(0.2, 1e9, 1e9, 0.05);
	dm_discovery_internal_small(1);
	CHECK(dm_discovery_turn(root, &e) == DM_OK);
	dm_discovery_internal_small(0);
	dm_discovery_internal_reset();
	dm_discovery_internal_knobs(60, 600, 900, 5);
	for (int i = 0; i < 3; i++) dm_mem_free(&m[i]);
	dm_db_close(db);
}

// #endregion

int main(void) {
	char dir[] = "/tmp/dm-pools-XXXXXX";
	if (!mkdtemp(dir)) return 2;
#define RUN(f)                                                                                     \
	do {                                                                                           \
		clock_t t0 = clock();                                                                      \
		f;                                                                                         \
		printf("  %-34s %.1f cpu s\n", #f, (double) (clock() - t0) / CLOCKS_PER_SEC);              \
	} while (0)
	RUN(test_restart_layout());
	RUN(test_draw_and_waterfill());
	RUN(test_rules());
	RUN(test_measure());
	RUN(test_builders(dir));
	RUN(test_build_from_db());
	RUN(test_turn_accounting());
	RUN(test_seed(dir));
	RUN(test_q4_batch(dir));
	RUN(test_gpu_regression());
	RUN(test_turns(dir));
	printf("test_pools: %d checks, %d failed\n", t_n, t_f);
	return t_f ? 1 : 0;
}
