#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lab.h"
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

static dm_sample *train, *val;
static size_t ntrain, nval;

static void make_pool(void) {
	static const int ARCH[] = {LAB_RANDOM,    LAB_GRADIENT, LAB_RECORDS,  LAB_P_PARADD,
							   LAB_P_PARGRAD, LAB_P_XOR,    LAB_P_DDELTA, LAB_P_AVG2D};
	enum
	{
		PER = 60
	};
	train = calloc(8 * PER, sizeof *train);
	val = calloc(8 * PER, sizeof *val);
	dm_sample* s = calloc(1, sizeof *s);
	for (size_t a = 0; a < sizeof ARCH / sizeof ARCH[0]; a++) {
		for (uint32_t i = 0; i < 4 * PER; i++) {
			dm_lab_gen(ARCH[a], 9, i, s, NULL);
			if (s->best_cost <= 2048) continue;
			s->family = (uint32_t) a * 8 + i % 8;
			if (i % 4 == 3 && nval < 8 * PER)
				val[nval++] = *s;
			else if (ntrain < 8 * PER)
				train[ntrain++] = *s;
		}
	}
	free(s);
}

static void small_cfg(dm_search_cfg* c) {
	dm_search_cfg_defaults(c);
	c->use_gpu = 0;
	c->nthreads = 2;
	c->probe = 32;
	c->prefilter = 12;
	c->enum_max = 3;
	c->beam = 128;
	c->children = 128;
	c->lag_start = 4;
	c->lag_max = 8;
	c->widen_after = 3;
	c->widths = 1 | 4;
	c->promote_pages = 8;
	c->promote_families = 2;
	c->seed = 77;
}

static dm_sample* copy_train(void) {
	dm_sample* t = malloc(ntrain * sizeof *t);
	memcpy(t, train, ntrain * sizeof *t);
	return t;
}

static void test_probe_order(void) {
	dm_sample* t = copy_train();
	dm_search_order_probe(t, ntrain, 16, 1);
	int seen[64] = {0}, distinct = 0, arch[8] = {0}, narch = 0;
	for (int i = 0; i < 16; i++) {
		int f = (int) t[i].family;
		if (!seen[f]++) distinct++;
		if (!arch[f / 8]++) narch++;
	}
	CHECK(distinct == 16);
	CHECK(narch >= 3);
	size_t same = 0;
	for (size_t i = 0; i < ntrain; i++) {
		for (size_t j = 0; j < ntrain; j++) {
			if (!memcmp(&train[i], &t[j], sizeof(dm_sample))) {
				same++;
				break;
			}
		}
	}
	CHECK(same == ntrain);
	free(t);
}

static void check_pop(const dm_search* s) {
	dm_cand* pop;
	size_t n = dm_search_pop(s, &pop);
	CHECK(n > 0);
	for (size_t i = 0; i < n; i++) {
		CHECK(pop[i].gain > 0);
		CHECK(i == 0 || pop[i - 1].own >= pop[i].own);
		CHECK(pop[i].own >= 0 && pop[i].own <= pop[i].gain + 64 && pop[i].row != NULL);
		CHECK(dm_dsl_valid(&pop[i].d));
		for (size_t j = i + 1; j < n && j < i + 8; j++) CHECK(pop[i].hash != pop[j].hash);
	}
	const dm_frontier_pt* fr;
	size_t nf = dm_search_frontier(s, &fr);
	CHECK(nf > 0);
	for (size_t i = 0; i < nf; i++) {
		for (size_t j = 0; j < nf; j++) {
			if (i == j) continue;
			CHECK(!(fr[j].gain >= fr[i].gain && fr[j].nops <= fr[i].nops));
		}
	}
}

static void test_search_and_resume(const char* dir) {
	dm_search_cfg c;
	small_cfg(&c);
	dm_sample *t1 = copy_train(), *t2 = copy_train();
	dm_search_order_probe(t1, ntrain, c.probe, c.seed);
	dm_search_order_probe(t2, ntrain, c.probe, c.seed);
	dm_search *a = dm_search_new(&c, t1, ntrain), *b = dm_search_new(&c, t2, ntrain);
	CHECK(a && b && !dm_search_gpu_active(a));
	// a fixed number of units reproduces the search
	for (int i = 0; i < 40; i++) {
		CHECK(dm_search_step(a, 0) == DM_OK);
		CHECK(dm_search_step(b, 0) == DM_OK);
	}
	CHECK(dm_search_evaluated(a) > 100 && dm_search_page_evals(a) > dm_search_evaluated(a));
	CHECK(dm_search_evaluated(a) == dm_search_evaluated(b));
	dm_cand *pa, *pb;
	size_t na = dm_search_pop(a, &pa), nb = dm_search_pop(b, &pb);
	CHECK(na == nb);
	for (size_t i = 0; i < na && i < nb; i++)
		CHECK(pa[i].hash == pb[i].hash && pa[i].gain == pb[i].gain);
	check_pop(a);
	CHECK(dm_search_last_improvement(a) > 0);
	printf(
		"  40 units: %llu programs, %llu page evaluations, population %zu, best gain %lld B, "
		"enum_done %d\n",
		(unsigned long long) dm_search_evaluated(a), (unsigned long long) dm_search_page_evals(a),
		na, na ? (long long) pa[0].gain : 0LL, dm_search_enum_done(a)
	);

	// timed step returns and grows the counters
	uint64_t before = dm_search_evaluated(a);
	CHECK(
		dm_search_step(a, 0.3) == DM_OK && dm_search_evaluated(a) > before &&
		dm_search_elapsed(a) > 0.2
	);

	// checkpoint round trip
	char path[600];
	snprintf(path, sizeof path, "%s/ckpt.bin", dir);
	dm_error e;
	CHECK(dm_search_save(a, path, &e) == DM_OK);
	snprintf(c.ckpt_path, sizeof c.ckpt_path, "%s", path);
	dm_search* r = dm_search_new(&c, t1, ntrain);
	CHECK(dm_search_resume(r, &e) == 1);
	dm_cand* pr;
	size_t nr = dm_search_pop(r, &pr);
	size_t nafter = dm_search_pop(a, &pa);
	CHECK(nr == nafter);
	size_t found = 0;
	for (size_t i = 0; i < nr; i++) {
		for (size_t j = 0; j < nafter; j++) {
			if (pr[i].hash == pa[j].hash && pr[i].gain == pa[j].gain) {
				found++;
				break;
			}
		}
	}
	CHECK(found == nr);
	CHECK(dm_search_evaluated(r) == dm_search_evaluated(a) && dm_search_last_improvement(r) > 0);
	CHECK(dm_search_step(r, 0.3) == DM_OK);
	check_pop(r);
	// a resume where nothing can beat the incumbent keeps no stale frontier gain
	const dm_frontier_pt* fa;
	CHECK(dm_search_frontier(a, &fa) > 0 && fa[0].gain > 0);
	dm_sample* t3 = copy_train();
	for (size_t i = 0; i < ntrain; i++) t3[i].best_cost = 4;
	dm_search* h = dm_search_new(&c, t3, ntrain);
	CHECK(dm_search_resume(h, &e) == 1);
	const dm_frontier_pt* fh;
	size_t nh = dm_search_frontier(h, &fh);
	int stale = 0;
	for (size_t i = 0; i < nh; i++) stale |= fh[i].gain > 0;
	CHECK(!stale);
	dm_search_free(h);
	free(t3);

	// bad checkpoints are refused, never crash
	FILE* f = fopen(path, "rb");
	uint8_t* buf = malloc(8 << 20);
	size_t len = f ? fread(buf, 1, 8 << 20, f) : 0;
	if (f) fclose(f);
	CHECK(len > 100);
	for (int mode = 0; mode < 5; mode++) {
		uint8_t* m = malloc(len);
		memcpy(m, buf, len);
		size_t l = len;
		if (mode == 0) l = len / 2;
		if (mode == 1) memcpy(m, "XXXXXXXX", 8);
		if (mode == 2) memset(m + 8 + 8 * 11, 0xff, 8);
		if (mode == 3) l = 9;
		if (mode == 4) {
			for (int k = 0; k < 40; k++) m[100 + k * 7 % (int) (len - 100)] ^= 0x5a;
		}
		snprintf(path, sizeof path, "%s/bad%d.bin", dir, mode);
		FILE* g = fopen(path, "wb");
		fwrite(m, 1, l, g);
		fclose(g);
		free(m);
		snprintf(c.ckpt_path, sizeof c.ckpt_path, "%s", path);
		dm_search* x = dm_search_new(&c, t1, ntrain);
		int rr = dm_search_resume(x, &e);
		if (mode < 4)
			CHECK(rr < 0);
		else
			CHECK(rr <= 1);
		dm_search_free(x);
	}
	free(buf);
	snprintf(c.ckpt_path, sizeof c.ckpt_path, "%s/none.bin", dir);
	dm_search* x = dm_search_new(&c, t1, ntrain);
	CHECK(dm_search_resume(x, &e) == 0);
	dm_search_free(x);

	// promotion on the validation split is verified clean
	dm_catalog_entry* ent;
	size_t ne;
	CHECK(dm_search_promote(a, val, nval, 64, &ent, &ne) == DM_OK);
	printf("  promoted %zu programs on %zu validation samples\n", ne, nval);
	for (size_t i = 0; i < ne; i++) {
		CHECK(ent[i].v.pages_bad == 0 && ent[i].v.pages_ok == ent[i].v.pages_won);
		CHECK(ent[i].gain_val > 0 && ent[i].wins_val >= 8 && ent[i].families_val >= 2);
	}
	free(ent);
	dm_search_free(a);
	dm_search_free(b);
	dm_search_free(r);
	free(t1);
	free(t2);
}

// the lab's planted par + d is found by the fit operator from a leaf, in a handful of generations
static void test_finds_paradd(void) {
	dm_search_cfg c;
	small_cfg(&c);
	c.widths = 4;
	c.children = 512;
	dm_sample* t = calloc(400, sizeof *t);
	size_t n = 0;
	dm_sample* s = calloc(1, sizeof *s);
	for (uint32_t i = 0; n < 400 && i < 4000; i++) {
		dm_lab_gen(i % 2 ? LAB_P_PARADD : LAB_RANDOM, 3, i, s, NULL);
		if (s->best_cost > 2048) {
			s->family = (uint32_t) (i % 2) * 8 + i % 8;
			t[n++] = *s;
		}
	}
	dm_search_order_probe(t, n, c.probe, c.seed);
	dm_search* se = dm_search_new(&c, t, n);
	char want[160];
	dm_lab_planted_text(LAB_P_PARADD, 3, want, sizeof want);
	dm_dsl pw;
	dm_dsl_parse(want, &pw, NULL);
	uint64_t hw = dm_dsl_hash(&pw);
	int hit = 0;
	for (int u = 0; u < 400 && !hit; u++) {
		dm_search_step(se, 0);
		dm_cand* pop;
		size_t np = dm_search_pop(se, &pop);
		for (size_t i = 0; i < np; i++) hit |= pop[i].hash == hw;
	}
	printf(
		"  par+d found: %d after %llu programs\n", hit, (unsigned long long) dm_search_evaluated(se)
	);
	CHECK(hit);
	dm_search_free(se);
	free(t);
	free(s);
}

static size_t lab_pool(dm_sample* t, size_t cap, uint64_t seed, int per) {
	dm_sample* s = calloc(1, sizeof *s);
	size_t n = 0;
	for (int a = 0; a < LAB_NARCH; a++) {
		int kept = 0;
		for (uint32_t i = 0; kept < per && i < 20u * (uint32_t) per && n < cap; i++) {
			dm_lab_gen(a, seed, i, s, NULL);
			if (s->best_cost <= 2048) continue;
			s->snap_id = (uint32_t) kept;
			s->family = (uint32_t) a * 8 + (uint32_t) kept % 8;
			s->split = (uint8_t) (kept % 100 < 70 ? 0 : kept % 100 < 85 ? 1 : 2);
			s->page = 1 + (uint32_t) kept % 7;
			t[n++] = *s;
			kept++;
		}
	}
	free(s);
	return n;
}

static int pop_has(const dm_search* se, const char* text) {
	dm_dsl p;
	dm_dsl_parse(text, &p, NULL);
	uint64_t h = dm_dsl_hash(&p);
	dm_cand* pop;
	size_t np = dm_search_pop(se, &pop);
	for (size_t i = 0; i < np; i++) {
		if (pop[i].hash == h) return 1;
	}
	return 0;
}

// slow, end to end: with all four widths searched the xor of two lags reaches the population. The
// evolution had tried w4 x2 and w4 x5 (useless alone) before the enumeration reached them, and the
// shared duplicate set then kept both out of the enumeration, so the size 3 program was never built
static void test_all_widths_find_xor(void) {
	enum
	{
		PER = 500,
		CAP = 17 * PER
	};
	dm_search_cfg c;
	dm_search_cfg_defaults(&c);
	c.use_gpu = 0;
	c.nthreads = 4;
	c.probe = 64;
	c.prefilter = 24;
	c.enum_max = 3;
	c.seed = 1;
	dm_sample *all = calloc(CAP, sizeof *all), *t = calloc(CAP, sizeof *t);
	size_t na = lab_pool(all, CAP, 1, PER), n = 0;
	for (size_t i = 0; i < na; i++) {
		if (all[i].split == 0) t[n++] = all[i];
	}
	dm_search_order_probe(t, n, c.probe, c.seed);
	dm_search* se = dm_search_new(&c, t, n);
	for (int u = 0; u < 300 && !dm_search_enum_done(se); u++) dm_search_step(se, 0);
	CHECK(dm_search_enum_done(se));
	CHECK(pop_has(se, "w4 x2 x5 ^"));
	for (int wi = 0; wi < 4; wi++) CHECK(dm_search_level_size_internal(se, wi, 1) == 15 + 8);
	dm_search_free(se);
	free(all);
	free(t);
}

// regression: programs with the same scores on every train sample kept the one registered first;
// the one with fewer bytes (then fewer ops) must win whatever the order
static void test_dedup_keeps_smaller(void) {
	static const char* V[2][2] = {
		{"w4 x1 x1 + x2 - k0 +", "w4 x1 x1 + x2 -"},      // fewer bytes
		{"w4 x1 x1 + x2 - k1 *", "w4 x1 x1 + x2 - k0 |"}, // same bytes, fewer ops
	};
	enum
	{
		CAP = 17 * 20
	};
	dm_search_cfg c;
	small_cfg(&c);
	c.widths = 4;
	dm_sample* t = calloc(CAP, sizeof *t);
	size_t n = lab_pool(t, CAP, 2, 20);
	dm_search_order_probe(t, n, c.probe, c.seed);
	for (int v = 0; v < 2; v++) {
		for (int rev = 0; rev < 2; rev++) {
			dm_search* se = dm_search_new(&c, t, n);
			dm_dsl p[2];
			for (int k = 0; k < 2; k++) dm_dsl_parse(V[v][rev ? 1 - k : k], &p[k], NULL);
			// one program per call, so the second meets the first through the population
			CHECK(dm_search_inject_internal(se, &p[0], 1) == DM_OK);
			CHECK(dm_search_inject_internal(se, &p[1], 1) == DM_OK);
			CHECK(pop_has(se, V[v][1]) && !pop_has(se, V[v][0]));
			// both in one batch
			dm_search* s2 = dm_search_new(&c, t, n);
			CHECK(dm_search_inject_internal(s2, p, 2) == DM_OK);
			CHECK(pop_has(s2, V[v][1]) && !pop_has(s2, V[v][0]));
			dm_search_free(se);
			dm_search_free(s2);
		}
	}
	free(t);
}

// regression: a program the evolution had tried was never handed to the enumeration, so it never
// became a building block; the two filters keep separate sets
static void test_enum_not_blocked_by_evolution(void) {
	enum
	{
		CAP = 17 * 10
	};
	dm_search_cfg c;
	small_cfg(&c);
	dm_sample* t = calloc(CAP, sizeof *t);
	size_t n = lab_pool(t, CAP, 3, 10);
	dm_search* se = dm_search_new(&c, t, n);
	dm_dsl p[2], q[2];
	// the evolution registers only what it scored, so a program its screen turned away may return
	dm_dsl_parse("w4 x5", &q[0], NULL);
	CHECK(dm_search_dedupe_internal(se, &q[0], 1, 1) == 1);
	dm_dsl_parse("w4 x5", &q[0], NULL);
	CHECK(dm_search_dedupe_internal(se, &q[0], 1, 1) == 1);
	dm_dsl_parse("w4 x7", &q[0], NULL);
	q[1] = q[0];
	CHECK(dm_search_dedupe_internal(se, q, 2, 1) == 1);
	dm_dsl_parse("w4 x5", &p[0], NULL);
	CHECK(dm_search_dedupe_internal(se, &p[0], 1, 0) == 1);
	dm_dsl_parse("w4 x5", &p[0], NULL);
	CHECK(dm_search_dedupe_internal(se, &p[0], 1, 0) == 0);
	dm_dsl_parse("w4 x5", &p[0], NULL);
	CHECK(dm_search_dedupe_internal(se, &p[0], 1, 1) == 0);
	// the evolution skips what the enumeration reached
	dm_dsl_parse("w4 x6", &p[1], NULL);
	CHECK(dm_search_dedupe_internal(se, &p[1], 1, 0) == 1);
	dm_dsl_parse("w4 x6", &p[1], NULL);
	CHECK(dm_search_dedupe_internal(se, &p[1], 1, 1) == 0);
	dm_search_free(se);
	free(t);
}

// regression: a constant fitted on a page was thrown away by the cheap screen on the leading probe
// samples whenever those held no page of its family, and then never tried again. The first 12
// samples here are random pages, so the planted par + d cannot win there; it is still found
static void test_fit_skips_blind_screen(void) {
	enum
	{
		N = 400,
		LEAD = 12
	};
	dm_search_cfg c;
	small_cfg(&c);
	c.widths = 4;
	c.children = 512;
	c.prefilter = LEAD;
	dm_sample *t = calloc(N, sizeof *t), *s = calloc(1, sizeof *s);
	size_t n = 0;
	for (uint32_t i = 0; n < LEAD && i < 400; i++) {
		dm_lab_gen(LAB_RANDOM, 3, i, s, NULL);
		s->family = i % 8;
		if (s->best_cost > 2048) t[n++] = *s;
	}
	for (uint32_t i = 0; n < N && i < 4000; i++) {
		dm_lab_gen(i % 2 ? LAB_P_PARADD : LAB_RANDOM, 3, 1000 + i, s, NULL);
		s->family = (uint32_t) (i % 2) * 8 + i % 8;
		if (s->best_cost > 2048) t[n++] = *s;
	}
	dm_search* se = dm_search_new(&c, t, n);
	char want[160];
	dm_lab_planted_text(LAB_P_PARADD, 3, want, sizeof want);
	int hit = 0;
	for (int u = 0; u < 120 && !hit; u++) {
		dm_search_step(se, 0);
		hit = pop_has(se, want);
	}
	CHECK(hit);
	dm_search_free(se);
	free(t);
	free(s);
}

// regression: a leaf whose cost row matched an earlier program's was dropped from the level lists;
// with lag_c = lag_s = 0 the leaves C, S and S-C all predict zero, and each is a building block
static void test_leaves_survive_equal_rows(void) {
	enum
	{
		N = 80
	};
	dm_search_cfg c;
	small_cfg(&c);
	c.probe = 32;
	dm_sample* t = calloc(N, sizeof *t);
	for (uint32_t i = 0; i < N; i++) {
		dm_lab_gen(LAB_RANDOM, 5, i, &t[i], NULL);
		t[i].family = i % 16;
		t[i].lag_c = t[i].lag_s = 0;
	}
	dm_search* se = dm_search_new(&c, t, N);
	dm_dsl p[4];
	static const char* L[4] = {"w1 C", "w1 S", "w1 S-C", "w1 S+C"};
	for (int k = 0; k < 4; k++) dm_dsl_parse(L[k], &p[k], NULL);
	CHECK(dm_search_absorb_internal(se, p, 4, 0, 1) == DM_OK);
	CHECK(dm_search_level_size_internal(se, 0, 1) == 4);
	dm_search_free(se);
	free(t);
}

static int exists(const char* root, const char* rel) {
	char p[800];
	snprintf(p, sizeof p, "%s/%s", root, rel);
	return access(p, F_OK) == 0;
}

static void write_pool(const char* root, const char* rel, int only_test_split) {
	char dir[800], p[900];
	snprintf(p, sizeof p, "%s/%s", root, rel);
	snprintf(dir, sizeof dir, "%s", p);
	*strrchr(dir, '/') = 0;
	dm_error e;
	dm_mkdir_p(dir, &e);
	FILE* f = fopen(p, "wb");
	for (size_t i = 0; i < ntrain + nval; i++) {
		dm_sample x = i < ntrain ? train[i] : val[i - ntrain];
		if (only_test_split) x.split = 2;
		fwrite(&x, sizeof x, 1, f);
	}
	fclose(f);
}

// a page zstd-1 codes cheaply lowers a stale catalog-only best_cost; noise keeps it
static void test_incumbent(void) {
	dm_sample* x = calloc(1, sizeof *x);
	for (int i = 0; i < DM_PAGE; i++) x->cur[i] = (uint8_t) i;
	x->best_cost = 3000;
	x->best = DM_P_STRIDE1;
	dm_discovery_incumbent(x);
	CHECK(x->best_cost < 600 && x->best == DM_P_ZSTD1);
	uint64_t z = 88172645463325252ull;
	for (int i = 0; i < DM_PAGE; i++) {
		z ^= z << 13, z ^= z >> 7, z ^= z << 17;
		x->cur[i] = (uint8_t) z;
	}
	x->best_cost = 3000;
	x->best = DM_P_STRIDE1;
	dm_discovery_incumbent(x);
	CHECK(x->best_cost == 3000 && x->best == DM_P_STRIDE1);
	free(x);
}

// the promote_pages threshold is a count on the whole validation split; a batch scales it, with a
// floor
static void test_promote_need(void) {
	CHECK(dm_promote_need(2000, 0) == 2000);
	CHECK(dm_promote_need(2000, 1.0) == 2000);
	CHECK(dm_promote_need(2000, 2048.0 / 60000.0) == 69);
	CHECK(dm_promote_need(2000, 0.001) == 30);
	CHECK(dm_promote_need(8, 0.5) == 8);
}

static void test_tick(const char* dir) {
	char root[700];
	snprintf(root, sizeof root, "%s/root", dir);
	dm_error e;
	dm_mkdir_p(root, &e);
	dm_discovery_internal_knobs(1.5, 0, 0.01, 0.05);
	CHECK(dm_discovery_tick(NULL, 1, &e) == DM_EINVAL);
	// no pool, then a pool of frozen test samples only: nothing starts
	CHECK(dm_discovery_tick(root, 1, &e) == DM_OK);
	CHECK(!exists(root, "keep/discovery/lab/ckpt.bin"));
	write_pool(root, "keep/lab/pool.bin", 1);
	CHECK(dm_discovery_tick(root, 1, &e) == DM_OK);
	CHECK(!exists(root, "keep/discovery/lab/ckpt.bin") && !exists(root, "keep/lab/catalog.json"));
	// a real pool in the lab slot writes under keep/lab, never to the real catalog
	write_pool(root, "keep/lab/pool.bin", 0);
	CHECK(dm_discovery_tick(root, 1, &e) == DM_OK);
	CHECK(
		exists(root, "keep/discovery/lab/ckpt.bin") && exists(root, "keep/discovery/lab/last.json")
	);
	CHECK(exists(root, "keep/discovery/lab/epoch-0001.json"));
	CHECK(!exists(root, "keep/catalog.json") && !exists(root, "keep/discovery/last.json"));
	CHECK(dm_discovery_tick(root, 1, &e) == DM_OK);
	CHECK(exists(root, "keep/discovery/lab/epoch-0002.json"));
	char p[800];
	snprintf(p, sizeof p, "%s/keep/discovery/lab/last.json", root);
	FILE* f = fopen(p, "r");
	char buf[4096] = {0};
	CHECK(f && fread(buf, 1, sizeof buf - 1, f) > 0);
	if (f) fclose(f);
	CHECK(
		strstr(buf, "\"evaluated\":") && strstr(buf, "\"last_improvement_at\":") &&
		strstr(buf, "\"epoch\":2")
	);
	{
		dm_buf lj = {0};
		CHECK(
			dm_read_file(p, &lj, 0, &e) == DM_OK && lj.n &&
			strstr((char*) lj.p, "\"promotion_check\":{\"need_pages\":") &&
			strstr((char*) lj.p, "\"top\":[")
		);
		dm_buf_free(&lj);
	}
	printf("  tick: %.200s\n", buf);
	// a restart resumes the checkpoint and keeps counting epochs
	dm_discovery_internal_reset();
	CHECK(dm_discovery_tick(root, 1, &e) == DM_OK);
	CHECK(exists(root, "keep/discovery/lab/epoch-0003.json"));
	// the tick holds promotion families only: release families are never loaded
	size_t nv, nr;
	dm_discovery_internal_loaded(1, &nv, &nr);
	CHECK(nv > 0 && nr == 0 && nv < nval);
	size_t nrel_pool = 0;
	for (size_t i = 0; i < nval; i++) nrel_pool += (size_t) dm_family_is_release(val[i].family);
	CHECK(nrel_pool > 0 && nv <= nval - nrel_pool);
	snprintf(p, sizeof p, "%s/keep/discovery/lab/last.json", root);
	f = fopen(p, "r");
	memset(buf, 0, sizeof buf);
	CHECK(f && fread(buf, 1, sizeof buf - 1, f) > 0);
	if (f) fclose(f);
	char want[64];
	snprintf(want, sizeof want, "\"val_promotion\":%zu", nv);
	CHECK(strstr(buf, want));
	// the release check scores the catalog on the other half and writes both halves' savings
	dm_catalog_entry ent;
	memset(&ent, 0, sizeof ent);
	dm_dsl_parse("w4 x1 x1 + x2 -", &ent.d, NULL);
	ent.v.pages_won = ent.v.pages_ok = 10;
	ent.gain_val = 4321;
	snprintf(p, sizeof p, "%s/keep/lab/catalog.json", root);
	CHECK(dm_catalog_write(p, &ent, 1, 3, &e) == DM_OK);
	CHECK(dm_discovery_release_check(root, 1, &e) == DM_OK);
	snprintf(p, sizeof p, "%s/keep/discovery/lab/release-0003.json", root);
	f = fopen(p, "r");
	memset(buf, 0, sizeof buf);
	CHECK(f && fread(buf, 1, sizeof buf - 1, f) > 0);
	if (f) fclose(f);
	CHECK(
		strstr(buf, "w4 x1 x1 + x2 -") && strstr(buf, "\"gain_promotion\":4321") &&
		strstr(buf, "\"holds\":1")
	);
	CHECK(dm_discovery_release_check(NULL, 1, &e) == DM_EINVAL);
	CHECK(dm_discovery_release_check("/nonexistent-root", 1, &e) == DM_OK);
	// the hash split is deterministic and roughly even
	int rel = 0;
	for (uint32_t fam = 0; fam < 400; fam++) rel += dm_family_is_release(fam);
	CHECK(rel > 120 && rel < 280);
	// the real slot
	write_pool(root, "keep/samples/pool.bin", 0);
	CHECK(dm_discovery_tick(root, 0, &e) == DM_OK);
	CHECK(exists(root, "keep/discovery/last.json") && exists(root, "keep/discovery/ckpt.bin"));
	// suspend checkpoints and frees the live search; a second suspend is a no-op; a tick resumes
	snprintf(p, sizeof p, "%s/keep/discovery/ckpt.bin", root);
	unlink(p);
	CHECK(dm_discovery_suspend(&e) == DM_OK && exists(root, "keep/discovery/ckpt.bin"));
	unlink(p);
	CHECK(dm_discovery_suspend(&e) == DM_OK && !exists(root, "keep/discovery/ckpt.bin"));
	CHECK(dm_discovery_tick(root, 0, &e) == DM_OK);
	CHECK(dm_discovery_suspend(&e) == DM_OK && exists(root, "keep/discovery/ckpt.bin"));
	dm_discovery_internal_reset();
}

int main(int argc, char** argv) {
	make_pool();
	printf("  pool: %zu train, %zu validation samples\n", ntrain, nval);
	CHECK(ntrain > 200 && nval > 60);
	char dir[] = "/tmp/dm-search-XXXXXX";
	if (!mkdtemp(dir)) return 2;
#define RUN(f)                                                                                     \
	do {                                                                                           \
		clock_t t0 = clock();                                                                      \
		f;                                                                                         \
		printf("  %-34s %.1f cpu s\n", #f, (double) (clock() - t0) / CLOCKS_PER_SEC);              \
	} while (0)
	RUN(test_probe_order());
	RUN(test_search_and_resume(dir));
	RUN(test_finds_paradd());
	RUN(test_dedup_keeps_smaller());
	RUN(test_enum_not_blocked_by_evolution());
	RUN(test_fit_skips_blind_screen());
	RUN(test_leaves_survive_equal_rows());
	RUN(test_promote_need());
	RUN(test_incumbent());
	RUN(test_tick(dir));
	if (argc > 1 && strcmp(argv[1], "slow") == 0) RUN(test_all_widths_find_xor());
	printf("test_search: %d checks, %d failed\n", t_n, t_f);
	return t_f ? 1 : 0;
}
