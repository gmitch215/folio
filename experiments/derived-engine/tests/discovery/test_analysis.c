#include "../../src/core/util.h"
#include "../../src/discovery/analysis.h"
#include "../../vendor/cjson/cJSON.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

static int checks, fails;
#define CHECK(c)                                                                                   \
	do {                                                                                           \
		checks++;                                                                                  \
		if (!(c)) {                                                                                \
			fails++;                                                                               \
			fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c);                        \
		}                                                                                          \
	} while (0)

static uint64_t rs = 0x9e3779b97f4a7c15ull;

static double unif(void) {
	rs ^= rs << 13;
	rs ^= rs >> 7;
	rs ^= rs << 17;
	return (double) (rs >> 11) * (1.0 / 9007199254740992.0);
}

// one priced page: live, costs 3000 everywhere except 10 for best (one of three predictors)
static void mkrow(dm_row* r, uint64_t bin, uint32_t snap, uint32_t fam, int best) {
	memset(r, 0, sizeof *r);
	r->bin_id = bin;
	r->snap_id = snap;
	r->page = (uint32_t) bin;
	r->family = fam;
	r->live = DM_PAGE;
	r->split = (uint8_t) (fam % 10 == 0 ? 1 : fam % 10 == 9 ? 2 : 0);
	for (int p = 0; p < DM_NPRED; p++) r->cost[p] = 3000;
	r->cost[best] = 10;
	r->changed = 0xFFFF;
	for (int k = 0; k < DM_NFEAT; k++) r->feat[k] = (float) unif();
}

static const int BEST[3] = {DM_P_ZERO, DM_P_MODULE, DM_P_STRIDE1};

// writes one rows file: the 24-byte header the price stage writes, then the records and a tail
static int write_rows(
	const char* dir, uint32_t snap, const dm_row* rows, size_t n, uint32_t schema, uint32_t count,
	size_t tail, dm_error* err
) {
	char path[512];
	snprintf(path, sizeof path, "%s/%u.bin", dir, snap);
	dm_buf b = {0};
	uint32_t hdr[4] = {0x31574f52u, schema, (uint32_t) sizeof(dm_row), count};
	dm_buf_put(&b, "DMROWS01", 8);
	dm_buf_put(&b, hdr, sizeof hdr);
	dm_buf_put(&b, rows, n * sizeof *rows);
	for (size_t i = 0; i < tail; i++) dm_buf_put(&b, "x", 1);
	int rc = dm_write_file(path, b.p, b.n, err);
	dm_buf_free(&b);
	return rc;
}

// per-snapshot rows: family i % 40, best predictor cycling over the three
static void make_snaps(const char* rows_dir, uint32_t snaps, uint32_t per, dm_error* err) {
	dm_row* rows = malloc(per * sizeof *rows);
	for (uint32_t s = 1; s <= snaps; s++) {
		for (uint32_t i = 0; i < per; i++)
			mkrow(&rows[i], (uint64_t) s * per + i, s, (s * per + i) % 40, BEST[i % 3]);
		write_rows(rows_dir, s, rows, per, DM_SCHEMA, 0, 0, err);
	}
	free(rows);
}

static char* slurp(const char* path) {
	dm_buf b = {0};
	dm_error e = {0};
	if (dm_read_file(path, &b, 1u << 24, &e) != DM_OK) return NULL;
	return (char*) b.p;
}

static cJSON* load_json(const char* path) {
	char* t = slurp(path);
	cJSON* j = t ? cJSON_Parse(t) : NULL;
	free(t);
	return j;
}

static void mkroot(char* base, size_t n, const char* tag) {
	snprintf(base, n, "/tmp/dm-analysis-test-%d-%s", (int) getpid(), tag);
	char p[600];
	dm_error e = {0};
	snprintf(p, sizeof p, "%s/keep/rows", base);
	dm_mkdir_p(p, &e);
	snprintf(p, sizeof p, "%s/out", base);
	dm_mkdir_p(p, &e);
}

// the Bootstrap percentile interval covers the true mean in at least 45 of 50 seeded trials
static void test_bootstrap_coverage(void) {
	int covered = 0;
	for (int trial = 0; trial < 50; trial++) {
		enum
		{
			F = 200
		};
		double num[F], den[F], lo = 0, hi = 0;
		for (int i = 0; i < F; i++) {
			num[i] = unif();
			den[i] = 1;
		}
		CHECK(dm_boot_ci(F, 1, num, den, 1000 + trial, 1000, &lo, &hi) == DM_OK);
		covered += lo <= 0.5 && 0.5 <= hi;
	}
	CHECK(covered >= 45);
	fprintf(stderr, "bootstrap: %d of 50 intervals cover 0.5\n", covered);
}

// catalog K = 3 covers every page, so its savings reach the oracle's; K = 1 cannot
static void test_run_catalog(void) {
	char base[300], rows[600], out[600], p[600];
	dm_error e = {0};
	mkroot(base, sizeof base, "run");
	snprintf(rows, sizeof rows, "%s/keep/rows", base);
	snprintf(out, sizeof out, "%s/out/analysis.json", base);
	make_snaps(rows, 4, 1000, &e);
	CHECK(dm_analysis_run(rows, out, &e) == DM_OK);
	cJSON* j = load_json(out);
	CHECK(j != NULL);
	if (j) {
		cJSON* sv = cJSON_GetObjectItem(cJSON_GetObjectItem(j, "catalog"), "savings");
		cJSON *k1 = cJSON_GetArrayItem(sv, 0), *k3 = cJSON_GetArrayItem(sv, 2);
		CHECK(cJSON_IsNumber(cJSON_GetObjectItem(k3, "value")));
		CHECK(cJSON_GetObjectItem(k3, "value")->valuedouble == 1.0);
		CHECK(cJSON_GetObjectItem(k1, "value")->valuedouble < 1.0);
		CHECK(cJSON_GetObjectItem(j, "test_rows_read") == NULL);
		CHECK(cJSON_GetObjectItem(j, "test_rows_skipped")->valuedouble > 0);
		CHECK(cJSON_GetObjectItem(cJSON_GetObjectItem(j, "catalog"), "exported_k")->valueint == 3);
		CHECK(cJSON_GetObjectItem(j, "pareto") && cJSON_IsString(cJSON_GetObjectItem(j, "pareto")));
		cJSON_Delete(j);
	}
	snprintf(p, sizeof p, "%s/out/selector.c", base);
	CHECK(access(p, F_OK) == 0);
	snprintf(p, sizeof p, "%s/out/selector.ts", base);
	CHECK(access(p, F_OK) == 0);
}

// stats for snapshots 1..4 turn the savings into a Pareto list with one row per K
static void test_pareto(void) {
	char base[300], rows[600], out[600], p[600];
	dm_error e = {0};
	mkroot(base, sizeof base, "pareto");
	snprintf(rows, sizeof rows, "%s/keep/rows", base);
	snprintf(out, sizeof out, "%s/out/analysis.json", base);
	make_snaps(rows, 4, 800, &e);
	snprintf(p, sizeof p, "%s/keep/snap_stats.jsonl", base);
	FILE* fp = fopen(p, "w");
	CHECK(fp != NULL);
	for (int s = 1; fp && s <= 4; s++) {
		fprintf(fp, "{\"snap\": %d, \"decode_ns_median\": [", s);
		for (int k = 0; k < DM_NPRED; k++) fprintf(fp, "%s%d", k ? ", " : "", 10 * (k + 1));
		fprintf(fp, "]}\n");
	}
	if (fp) fclose(fp);
	CHECK(dm_analysis_run(rows, out, &e) == DM_OK);
	cJSON* j = load_json(out);
	CHECK(j != NULL);
	if (j) {
		cJSON* pa = cJSON_GetObjectItem(j, "pareto");
		CHECK(cJSON_IsArray(pa) && cJSON_GetArraySize(pa) == DM_NPRED - 1);
		cJSON* first = cJSON_GetArrayItem(pa, 0);
		CHECK(cJSON_IsNumber(cJSON_GetObjectItem(first, "decode_ns")));
		cJSON_Delete(j);
	}
}

// the frozen test refuses without the flag file, runs once with it, and refuses to run again
static void test_frozen(void) {
	char base[300], rows[600], out[600], tree[600], fr[600], ctl[600];
	dm_error e = {0};
	mkroot(base, sizeof base, "frozen");
	snprintf(rows, sizeof rows, "%s/keep/rows", base);
	snprintf(out, sizeof out, "%s/out/analysis.json", base);
	snprintf(tree, sizeof tree, "%s/out/selector.tree", base);
	snprintf(fr, sizeof fr, "%s/out/frozen.json", base);
	snprintf(ctl, sizeof ctl, "%s/ctl", base);
	make_snaps(rows, 4, 800, &e);
	CHECK(dm_analysis_run(rows, out, &e) == DM_OK);
	CHECK(dm_analysis_frozen(rows, tree, fr, &e) == DM_EREFUSE);
	CHECK(access(fr, F_OK) != 0);
	dm_mkdir_p(ctl, &e);
	snprintf(ctl, sizeof ctl, "%s/ctl/frozen-ok", base);
	CHECK(dm_write_file(ctl, "", 0, &e) == DM_OK);
	CHECK(dm_analysis_frozen(rows, tree, fr, &e) == DM_OK);
	cJSON* j = load_json(fr);
	CHECK(j != NULL);
	if (j) {
		CHECK(cJSON_GetObjectItem(j, "reads") != NULL);
		CHECK(cJSON_GetObjectItem(j, "catalog_savings") != NULL);
		cJSON* l0 = cJSON_GetArrayItem(cJSON_GetObjectItem(j, "ladder"), 0);
		CHECK(l0 && cJSON_GetObjectItem(l0, "aggregates") != NULL);
		cJSON_Delete(j);
	}
	CHECK(dm_analysis_frozen(rows, tree, fr, &e) == DM_EREFUSE);
}

// a file of another schema is an error; a partial trailing record is skipped and counted
static void test_formats(void) {
	char base[300], rows[600], out[600];
	dm_error e = {0};
	mkroot(base, sizeof base, "format");
	snprintf(rows, sizeof rows, "%s/keep/rows", base);
	snprintf(out, sizeof out, "%s/out/analysis.json", base);
	dm_row r[40];
	for (uint32_t i = 0; i < 40; i++) mkrow(&r[i], i, 1, i % 40, BEST[i % 3]);
	write_rows(rows, 1, r, 40, DM_SCHEMA, 0, 50, &e);
	write_rows(rows, 2, r, 40, DM_SCHEMA + 1, 0, 0, &e);
	CHECK(dm_analysis_run(rows, out, &e) == DM_EINVAL);
	snprintf(rows, sizeof rows, "%s/keep/rows", base);
	char bad[1200];
	snprintf(bad, sizeof bad, "%s/2.bin", rows);
	unlink(bad);
	// an older schema waits for re-pricing: skipped and counted, not an error
	write_rows(rows, 3, r, 40, DM_SCHEMA - 1, 0, 0, &e);
	CHECK(dm_analysis_run(rows, out, &e) == DM_OK);
	cJSON* j = load_json(out);
	CHECK(j != NULL);
	if (j) {
		cJSON* rd = cJSON_GetObjectItem(j, "reads");
		CHECK(cJSON_GetObjectItem(rd, "partial_tail_bytes")->valuedouble == 50);
		CHECK(cJSON_GetObjectItem(rd, "rows")->valuedouble == 40);
		CHECK(cJSON_GetObjectItem(rd, "stale_schema_files")->valuedouble == 1);
		cJSON_Delete(j);
	}
}

// the streaming bound: 3 million rows, peak RSS under 500 MB (run with the argument "slow")
static void test_streaming(void) {
	char base[300], rows[600], out[600];
	dm_error e = {0};
	mkroot(base, sizeof base, "stream");
	snprintf(rows, sizeof rows, "%s/keep/rows", base);
	snprintf(out, sizeof out, "%s/out/analysis.json", base);
	make_snaps(rows, 30, 100000, &e);
	CHECK(dm_analysis_run(rows, out, &e) == DM_OK);
	struct rusage ru;
	getrusage(RUSAGE_SELF, &ru);
	long mb = ru.ru_maxrss / 1024; // Linux reports KB
	fprintf(stderr, "streaming: peak RSS %ld MB over 3,000,000 rows\n", mb);
	CHECK(mb < 500);
}

// one instantiate-image page: snapshot 0 with the init flag
static void mkinit(dm_row* r, uint64_t bin, uint32_t fam, int best) {
	mkrow(r, bin, 0, fam, best);
	r->flags = DM_ROW_INIT;
}

// the instantiate image is its own block with its own reads; snapshot figures do not move
static void test_init_block(void) {
	char base[300], rows[600], init[600], out[600], other[300], rows2[600], out2[600];
	dm_error e = {0};
	mkroot(base, sizeof base, "init");
	snprintf(rows, sizeof rows, "%s/keep/rows", base);
	snprintf(init, sizeof init, "%s/keep/init-rows", base);
	snprintf(out, sizeof out, "%s/out/analysis.json", base);
	dm_mkdir_p(init, &e);
	uint64_t seed0 = rs;
	make_snaps(rows, 4, 1000, &e);
	enum
	{
		N = 1200
	};
	dm_row ir[N];
	uint64_t pages[2] = {0, 0}, zeros[2] = {0, 0};
	for (uint32_t i = 0; i < N; i++) {
		mkinit(&ir[i], 1000000 + i, i % 40, BEST[i % 3]);
		int sp = ir[i].split;
		if (sp == 2) continue;
		pages[sp]++;
		zeros[sp] += BEST[i % 3] == DM_P_ZERO;
	}
	CHECK(write_rows(init, 7, ir, N, DM_SCHEMA, 0, 0, &e) == DM_OK);
	CHECK(dm_analysis_run(rows, out, &e) == DM_OK);

	mkroot(other, sizeof other, "noinit");
	snprintf(rows2, sizeof rows2, "%s/keep/rows", other);
	snprintf(out2, sizeof out2, "%s/out/analysis.json", other);
	rs = seed0; // mkrow draws features from rs; both fixtures must match
	make_snaps(rows2, 4, 1000, &e);
	CHECK(dm_analysis_run(rows2, out2, &e) == DM_OK);

	cJSON *a = load_json(out), *b = load_json(out2);
	CHECK(a != NULL && b != NULL);
	if (a && b) {
		static const char* const same[] = {"families",        "reservoir", "ladder",
										   "catalog",         "selector",  "learning_curve",
										   "catalog_selector"};
		for (size_t k = 0; k < sizeof same / sizeof same[0]; k++) {
			char* x = cJSON_PrintUnformatted(cJSON_GetObjectItem(a, same[k]));
			char* y = cJSON_PrintUnformatted(cJSON_GetObjectItem(b, same[k]));
			CHECK(x && y && !strcmp(x, y));
			free(x);
			free(y);
		}
		cJSON* in = cJSON_GetObjectItem(a, "instantiate");
		CHECK(cJSON_IsObject(in));
		cJSON* rd = cJSON_GetObjectItem(in, "reads");
		CHECK(rd && cJSON_GetObjectItem(rd, "rows")->valuedouble == N);
		cJSON* tr = cJSON_GetObjectItem(in, "train");
		cJSON* va = cJSON_GetObjectItem(in, "validation");
		CHECK(tr && va && !cJSON_GetObjectItem(in, "test"));
		if (tr && va) {
			CHECK(cJSON_GetObjectItem(tr, "pages")->valuedouble == pages[0]);
			CHECK(cJSON_GetObjectItem(va, "pages")->valuedouble == pages[1]);
			CHECK(cJSON_GetObjectItem(va, "zero_pages")->valuedouble == zeros[1]);
			CHECK(fabs(cJSON_GetObjectItem(va, "base_expansion")->valuedouble - 409.6) < 1e-9);
			CHECK(cJSON_IsNumber(cJSON_GetObjectItem(va, "selector_expansion")));
			cJSON* mix = cJSON_GetObjectItem(va, "mix");
			CHECK(mix && cJSON_GetObjectItem(mix, "zero")->valuedouble == zeros[1]);
		}
		cJSON_Delete(a);
	}
	if (b) {
		cJSON* in = cJSON_GetObjectItem(b, "instantiate");
		CHECK(cJSON_IsString(in) && strstr(cJSON_GetStringValue(in), "not measured"));
		cJSON_Delete(b);
	}
}

// mixed families leave the frozen test and are counted; a malformed list refuses the run
static void test_frozen_mixed(void) {
	char base[300], rows[600], out[600], tree[600], ctl[600], mx[600], p[900];
	char fr0[900], fr1[900], fr2[900];
	dm_error e = {0};
	mkroot(base, sizeof base, "mixed");
	snprintf(rows, sizeof rows, "%s/keep/rows", base);
	snprintf(out, sizeof out, "%s/out/analysis.json", base);
	snprintf(tree, sizeof tree, "%s/out/selector.tree", base);
	snprintf(ctl, sizeof ctl, "%s/ctl", base);
	snprintf(mx, sizeof mx, "%s/keep/mixed_families.txt", base);
	snprintf(fr0, sizeof fr0, "%s/out/frozen-none.json", base);
	snprintf(fr1, sizeof fr1, "%s/out/frozen-mixed.json", base);
	snprintf(fr2, sizeof fr2, "%s/out/frozen-bad.json", base);
	make_snaps(rows, 4, 800, &e);
	CHECK(dm_analysis_run(rows, out, &e) == DM_OK);
	dm_mkdir_p(ctl, &e);
	snprintf(p, sizeof p, "%s/frozen-ok", ctl);
	CHECK(dm_write_file(p, "", 0, &e) == DM_OK);

	// no list: the four test families are all priced
	CHECK(dm_analysis_frozen(rows, tree, fr0, &e) == DM_OK);
	cJSON* j = load_json(fr0);
	CHECK(j != NULL);
	if (j) {
		CHECK(cJSON_GetObjectItem(j, "families")->valuedouble == 4);
		cJSON* m = cJSON_GetObjectItem(j, "mixed_families");
		CHECK(m && cJSON_GetObjectItem(m, "listed")->valuedouble == 0);
		CHECK(m && cJSON_GetObjectItem(m, "excluded")->valuedouble == 0);
		cJSON_Delete(j);
	}

	// 19 is a test family (80 rows over the four snapshots); 7 is a train family
	CHECK(dm_write_file(mx, "19\n7\n", 5, &e) == DM_OK);
	CHECK(dm_analysis_frozen(rows, tree, fr1, &e) == DM_OK);
	j = load_json(fr1);
	CHECK(j != NULL);
	if (j) {
		CHECK(cJSON_GetObjectItem(j, "families")->valuedouble == 3);
		cJSON* m = cJSON_GetObjectItem(j, "mixed_families");
		CHECK(m && cJSON_GetObjectItem(m, "listed")->valuedouble == 2);
		CHECK(m && cJSON_GetObjectItem(m, "excluded")->valuedouble == 1);
		CHECK(m && cJSON_GetObjectItem(m, "rows_excluded")->valuedouble == 80);
		cJSON_Delete(j);
	}

	CHECK(dm_write_file(mx, "19\nxx\n", 6, &e) == DM_OK);
	CHECK(dm_analysis_frozen(rows, tree, fr2, &e) == DM_EINVAL);
	CHECK(access(fr2, F_OK) != 0);
}

// a ladder root is its own snapshot: its pages take its own decode medians
static void test_root_pareto(void) {
	char base[300], rows[600], out[600], p[600];
	dm_error e = {0};
	mkroot(base, sizeof base, "root");
	snprintf(rows, sizeof rows, "%s/keep/rows", base);
	snprintf(out, sizeof out, "%s/out/analysis.json", base);
	make_snaps(rows, 4, 800, &e);
	dm_row r[800];
	for (uint32_t i = 0; i < 800; i++) {
		mkrow(&r[i], 9000000 + i, 9, i % 40, BEST[i % 3]);
		r[i].flags = DM_ROW_PARENT;
	}
	CHECK(write_rows(rows, 9, r, 800, DM_SCHEMA, 0, 0, &e) == DM_OK);
	snprintf(p, sizeof p, "%s/keep/snap_stats.jsonl", base);
	FILE* fp = fopen(p, "w");
	CHECK(fp != NULL);
	static const int snaps[] = {1, 2, 3, 4, 9};
	for (size_t s = 0; fp && s < sizeof snaps / sizeof snaps[0]; s++) {
		fprintf(fp, "{\"snap\": %d, \"decode_ns_median\": [", snaps[s]);
		for (int k = 0; k < DM_NPRED; k++) fprintf(fp, "%s%d", k ? ", " : "", 100 * snaps[s]);
		fprintf(fp, "]}\n");
	}
	if (fp) fclose(fp);
	CHECK(dm_analysis_run(rows, out, &e) == DM_OK);
	cJSON* j = load_json(out);
	CHECK(j != NULL);
	if (j) {
		cJSON* first = cJSON_GetArrayItem(cJSON_GetObjectItem(j, "pareto"), 0);
		// 80 validation pages in each of the five snapshot files, priced at 100 ns x snapshot id
		CHECK(first && cJSON_GetObjectItem(first, "pages")->valuedouble == 400);
		CHECK(first && fabs(cJSON_GetObjectItem(first, "decode_ns")->valuedouble - 152000) < 0.5);
		cJSON_Delete(j);
	}
}

// a live row with every predictor at cost bytes and no parent
static void mkrowc(dm_row* r, uint64_t bin, uint32_t snap, uint32_t fam, uint16_t cost) {
	memset(r, 0, sizeof *r);
	r->bin_id = bin;
	r->snap_id = snap;
	r->page = (uint32_t) bin;
	r->family = fam;
	r->live = DM_PAGE;
	for (int p = 0; p < DM_NPRED; p++) r->cost[p] = cost;
	r->changed = 0xFFFF;
}

static double num_of(const cJSON* o, const char* key) {
	cJSON* x = o ? cJSON_GetObjectItem(o, key) : NULL;
	return cJSON_IsNumber(x) ? x->valuedouble : NAN;
}

static int close_to(double a, double b) {
	return fabs(a - b) <= 1e-9 * fabs(b);
}

static cJSON* find_regime(cJSON* arr, const char* name) {
	for (int i = 0; arr && i < cJSON_GetArraySize(arr); i++) {
		cJSON* x = cJSON_GetArrayItem(arr, i);
		cJSON* n = cJSON_GetObjectItem(x, "regime");
		if (n && !strcmp(cJSON_GetStringValue(n), name)) return x;
	}
	return NULL;
}

// ten train families; family i has i + 1 snapshots of 20 pages, each page costing C[i] bytes, so
// every aggregation has a closed form. Family index 2 has no stats line (unknown q); the others
// get q = i % 6, which puts families 3, 4, 5 and 9 at q >= 3.
static void test_aggregates(void) {
	char base[300], rows[600], out[600], p[600];
	dm_error e = {0};
	mkroot(base, sizeof base, "agg");
	snprintf(rows, sizeof rows, "%s/keep/rows", base);
	snprintf(out, sizeof out, "%s/out/analysis.json", base);
	static const uint32_t F[10] = {1, 2, 3, 4, 5, 6, 7, 8, 11, 12};
	static const uint16_t C[10] = {10, 20, 40, 80, 160, 320, 640, 1280, 2000, 4000};
	dm_row r[20];
	snprintf(p, sizeof p, "%s/keep/snap_stats.jsonl", base);
	FILE* st = fopen(p, "w");
	snprintf(p, sizeof p, "%s/keep/domains.tsv", base);
	FILE* dt = fopen(p, "w");
	CHECK(st != NULL && dt != NULL);
	uint32_t snap = 0;
	for (int i = 0; i < 10; i++) {
		if (dt) fprintf(dt, "%u\t%s\n", F[i], i < 5 ? "alpha" : "beta");
		for (int s = 0; s <= i; s++) {
			snap++;
			for (int k = 0; k < 20; k++) mkrowc(&r[k], snap * 100 + k, snap, F[i], C[i]);
			CHECK(write_rows(rows, snap, r, 20, DM_SCHEMA, 0, 0, &e) == DM_OK);
			if (!st || i == 2) continue;
			fprintf(st, "{\"snap\": %u, \"q\": %d, \"decode_ns_median\": [", snap, i % 6);
			for (int k = 0; k < DM_NPRED; k++) fprintf(st, "%s10", k ? ", " : "");
			fprintf(st, "]}\n");
		}
	}
	if (st) fclose(st);
	if (dt) fclose(dt);
	CHECK(dm_analysis_run(rows, out, &e) == DM_OK);
	cJSON* j = load_json(out);
	CHECK(j != NULL);
	if (!j) return;
	// no stats line carries a chain here, so the checkpoint table reports not measured
	CHECK(cJSON_IsString(cJSON_GetObjectItem(j, "checkpoints")));

	// the closed forms: pooled ratios over snapshots, family and domain units, and the worst family
	double byte_n = 0, byte_d = 0, snap_n = 0, snap_c = 0, fam_n = 0, worst = INFINITY;
	double dom_n[2] = {0, 0}, dom_d[2] = {0, 0};
	for (int i = 0; i < 10; i++) {
		double rows_i = (i + 1) * 20.0;
		byte_n += rows_i * 4096;
		byte_d += rows_i * C[i];
		snap_n += (i + 1) * 4096.0 / C[i];
		snap_c += i + 1;
		fam_n += 4096.0 / C[i];
		dom_n[i < 5 ? 0 : 1] += rows_i * 4096;
		dom_d[i < 5 ? 0 : 1] += rows_i * C[i];
		if (4096.0 / C[i] < worst) worst = 4096.0 / C[i];
	}
	double exp_dom = (dom_n[0] / dom_d[0] + dom_n[1] / dom_d[1]) / 2;

	CHECK(num_of(cJSON_GetObjectItem(j, "reads"), "rows") == 1100);
	CHECK(num_of(cJSON_GetObjectItem(j, "families"), "train") == 10);
	cJSON* ov = cJSON_GetObjectItem(cJSON_GetObjectItem(j, "ladder"), "overall");
	cJSON* el = find_regime(ov, "oracle_std");
	CHECK(el != NULL);
	if (el) {
		cJSON* ag = cJSON_GetObjectItem(el, "aggregates");
		CHECK(close_to(num_of(el, "value"), byte_n / byte_d));
		CHECK(close_to(num_of(cJSON_GetObjectItem(ag, "snapshot"), "value"), snap_n / snap_c));
		CHECK(close_to(num_of(cJSON_GetObjectItem(ag, "family"), "value"), fam_n / 10));
		CHECK(close_to(num_of(cJSON_GetObjectItem(ag, "domain"), "value"), exp_dom));
		CHECK(close_to(num_of(cJSON_GetObjectItem(ag, "worst_decile"), "value"), worst));
		CHECK(num_of(cJSON_GetObjectItem(ag, "domain"), "domains") == 2);
		CHECK(num_of(cJSON_GetObjectItem(ag, "family"), "units") == 10);
		CHECK(num_of(cJSON_GetObjectItem(ag, "snapshot"), "units") == 10);
	}

	// q levels: families per level, rows per level, and M3 at a level with one family
	cJSON* ql = cJSON_GetObjectItem(j, "q_levels");
	static const double FAM_Q[7] = {2, 2, 1, 2, 1, 1, 1};
	static const double ROWS_Q[7] = {160, 200, 180, 280, 100, 120, 60};
	CHECK(cJSON_GetArraySize(ql) == 7);
	for (int i = 0; ql && i < 7 && i < cJSON_GetArraySize(ql); i++) {
		cJSON* lv = cJSON_GetArrayItem(ql, i);
		CHECK(num_of(lv, "families") == FAM_Q[i]);
		CHECK(num_of(lv, "rows") == ROWS_Q[i]);
	}
	cJSON* q4 = cJSON_GetArraySize(ql) > 4 ? cJSON_GetArrayItem(ql, 4) : NULL;
	cJSON* q4o = find_regime(cJSON_GetObjectItem(q4, "m3"), "oracle_std");
	CHECK(q4o && close_to(num_of(q4o, "value"), 4096.0 / C[4]));
	CHECK(
		q4o &&
		close_to(
			num_of(
				cJSON_GetObjectItem(cJSON_GetObjectItem(q4o, "aggregates"), "worst_decile"), "value"
			),
			4096.0 / C[4]
		)
	);
	cJSON* qu = cJSON_GetArraySize(ql) > 6 ? cJSON_GetArrayItem(ql, 6) : NULL;
	cJSON* quo = find_regime(cJSON_GetObjectItem(qu, "m3"), "oracle_std");
	CHECK(quo && close_to(num_of(quo, "value"), 4096.0 / C[2]));

	// headline over q >= 3: families 3, 4, 5 and 9
	double hn = 0, hd = 0;
	static const int HI[4] = {3, 4, 5, 9};
	for (int k = 0; k < 4; k++) {
		hn += (HI[k] + 1) * 20.0 * 4096;
		hd += (HI[k] + 1) * 20.0 * C[HI[k]];
	}
	CHECK(cJSON_GetObjectItem(j, "headline_q3") == NULL);
	cJSON* hq = cJSON_GetObjectItem(j, "headline_q3_corpus");
	CHECK(num_of(hq, "families") == 4);
	CHECK(num_of(hq, "rows") == 500);
	cJSON* hm = find_regime(cJSON_GetObjectItem(hq, "m3"), "oracle_std");
	CHECK(hm && close_to(num_of(hm, "value"), hn / hd));
	// no stats line names a ladder, so no snapshot is an adapter's
	CHECK(num_of(cJSON_GetObjectItem(j, "headline_q4_adapters"), "rows") == 0);
	CHECK(num_of(cJSON_GetObjectItem(j, "headline_q3plus_combined"), "rows") == 500);
	cJSON_Delete(j);
}

// a string member, or "" when it is missing or not a string
static const char* str_of(const cJSON* o, const char* key) {
	cJSON* x = o ? cJSON_GetObjectItem(o, key) : NULL;
	return cJSON_IsString(x) ? x->valuestring : "";
}

// writes one stats line with a ladder and, for an adapter snapshot, its workload family
static void stats_ladder(FILE* fp, uint32_t snap, int q, int ladder, const char* wf) {
	fprintf(fp, "{\"snap\": %u, \"q\": %d, \"ladder\": %d, ", snap, q, ladder);
	if (wf) fprintf(fp, "\"wfamily\": \"%s\", ", wf);
	fprintf(fp, "\"decode_ns_median\": [");
	for (int k = 0; k < DM_NPRED; k++) fprintf(fp, "%s10", k ? ", " : "");
	fprintf(fp, "]}\n");
}

// R7, R8, R9 and R10: three populations answer to Q3 and above, one each. Snapshots 1 and 2 are
// corpus runs at q 3 and 4 (families 1, 2), 3 is a corpus run at q 2 (family 3), 4 and 5 are
// adapter runs at q 4 in two workload families that share binary family 4, and 6 is an adapter run
// at q 2 (family 5). Every page has all predictors at one cost per snapshot, so each ratio has a
// closed form.
static void test_adapter_views(void) {
	char base[300], rows[600], out[600], p[600];
	dm_error e = {0};
	mkroot(base, sizeof base, "adapt");
	snprintf(rows, sizeof rows, "%s/keep/rows", base);
	snprintf(out, sizeof out, "%s/out/analysis.json", base);
	static const uint32_t FAM[6] = {1, 2, 3, 4, 4, 5};
	static const uint16_t COST[6] = {100, 200, 50, 1000, 2000, 3000};
	static const int Q[6] = {3, 4, 2, 4, 4, 2};
	static const int LAD[6] = {0, 0, 0, 5, 5, 5};
	static const char* const WF[6] = {NULL, NULL, NULL, "wa", "wb", "wc"};
	snprintf(p, sizeof p, "%s/keep/snap_stats.jsonl", base);
	FILE* st = fopen(p, "w");
	CHECK(st != NULL);
	dm_row r[20];
	for (uint32_t s = 0; s < 6; s++) {
		for (int k = 0; k < 20; k++) mkrowc(&r[k], (s + 1) * 100 + k, s + 1, FAM[s], COST[s]);
		CHECK(write_rows(rows, s + 1, r, 20, DM_SCHEMA, 0, 0, &e) == DM_OK);
		if (st) stats_ladder(st, s + 1, Q[s], LAD[s], WF[s]);
	}
	if (st) fclose(st);
	CHECK(dm_analysis_run(rows, out, &e) == DM_OK);
	cJSON* j = load_json(out);
	CHECK(j != NULL);
	if (!j) return;

	CHECK(cJSON_GetObjectItem(j, "headline_q3") == NULL);
	cJSON* hc = cJSON_GetObjectItem(j, "headline_q3_corpus");
	CHECK(num_of(hc, "rows") == 40 && num_of(hc, "families") == 2);
	cJSON* o = find_regime(cJSON_GetObjectItem(hc, "m3"), "oracle_std");
	CHECK(o && close_to(num_of(o, "value"), 163840.0 / 6000.0));
	CHECK(o && !strcmp(str_of(o, "weighting"), "byte"));

	cJSON* ha = cJSON_GetObjectItem(j, "headline_q4_adapters");
	CHECK(num_of(ha, "rows") == 40 && num_of(ha, "families") == 1);
	CHECK(num_of(ha, "workload_families") == 2);
	o = find_regime(cJSON_GetObjectItem(ha, "m3"), "oracle_std");
	CHECK(o && close_to(num_of(o, "value"), 163840.0 / 60000.0));
	// the workload family unit: two units, the mean of 4096 / 1000 and 4096 / 2000
	o = find_regime(cJSON_GetObjectItem(ha, "m3_by_workload_family"), "oracle_std");
	cJSON* fa = o ? cJSON_GetObjectItem(cJSON_GetObjectItem(o, "aggregates"), "family") : NULL;
	CHECK(fa && num_of(fa, "units") == 2 && close_to(num_of(fa, "value"), (4.096 + 2.048) / 2));
	CHECK(o && close_to(num_of(o, "value"), 163840.0 / 60000.0));

	cJSON* hb = cJSON_GetObjectItem(j, "headline_q3plus_combined");
	CHECK(num_of(hb, "rows") == 80 && num_of(hb, "families") == 3);
	o = find_regime(cJSON_GetObjectItem(hb, "m3"), "oracle_std");
	CHECK(o && close_to(num_of(o, "value"), 327680.0 / 66000.0));

	// q levels keep adapter snapshots at their run's q and now say how many rows they are
	cJSON* ql = cJSON_GetObjectItem(j, "q_levels");
	CHECK(cJSON_GetArraySize(ql) == 7);
	static const double ROWS[3] = {40, 20, 60}, AROWS[3] = {20, 0, 40};
	for (int i = 0; i < 3; i++) {
		cJSON* lv = cJSON_GetArrayItem(ql, 2 + i);
		CHECK(num_of(lv, "rows") == ROWS[i] && num_of(lv, "adapter_rows") == AROWS[i]);
	}

	// R9: the aggregation definitions and the weighting of every regime
	cJSON* ag = cJSON_GetObjectItem(j, "aggregation");
	CHECK(ag && strstr(str_of(ag, "value"), "ratio of sums"));
	CHECK(
		ag && cJSON_IsString(cJSON_GetObjectItem(ag, "snapshot")) &&
		cJSON_IsString(cJSON_GetObjectItem(ag, "family")) &&
		cJSON_IsString(cJSON_GetObjectItem(ag, "domain")) &&
		cJSON_IsString(cJSON_GetObjectItem(ag, "worst_decile"))
	);
	cJSON* ov = cJSON_GetObjectItem(cJSON_GetObjectItem(j, "ladder"), "overall");
	for (int i = 0; i < cJSON_GetArraySize(ov); i++)
		CHECK(!strcmp(str_of(cJSON_GetArrayItem(ov, i), "weighting"), "byte"));

	// R10: a population string on every block that had none
	static const char* const POPS[] = {
		"population",
		"m8_by_fuel_gap_population",
		"ladder_population",
		"catalog_selector_population",
		"learning_curve_population",
		"shift_population",
		"pareto_population",
		"checkpoints_population",
		"q_levels_population",
		"instantiate_population"
	};
	for (size_t i = 0; i < sizeof POPS / sizeof POPS[0]; i++) {
		cJSON* x = cJSON_GetObjectItem(j, POPS[i]);
		CHECK(cJSON_IsString(x) && *x->valuestring);
	}
	cJSON* cat = cJSON_GetObjectItem(j, "catalog");
	CHECK(cJSON_IsString(cJSON_GetObjectItem(cat, "savings_population")));
	CHECK(cJSON_IsString(cJSON_GetObjectItem(cJSON_GetObjectItem(j, "m8"), "population")));
	CHECK(cJSON_IsString(cJSON_GetObjectItem(cJSON_GetObjectItem(j, "selector"), "population")));
	CHECK(cJSON_IsString(cJSON_GetObjectItem(cJSON_GetObjectItem(j, "families"), "population")));
	CHECK(cJSON_IsString(cJSON_GetObjectItem(cJSON_GetObjectItem(j, "reservoir"), "population")));
	static const char* const HEADS[3] = {
		"headline_q3_corpus", "headline_q4_adapters", "headline_q3plus_combined"
	};
	for (int i = 0; i < 3; i++) {
		cJSON* h = cJSON_GetObjectItem(j, HEADS[i]);
		CHECK(cJSON_IsString(cJSON_GetObjectItem(h, "population")));
		CHECK(cJSON_IsString(cJSON_GetObjectItem(h, "catalog_savings_population")));
	}
	CHECK(*str_of(j, "population") && !strstr(str_of(j, "population"), "synthetic"));
	cJSON_Delete(j);
}

// R9: the domain bootstrap draws inside each domain, so a domain with one family is in every
// replicate and two one-family domains give a degenerate interval
static void test_domain_bootstrap(void) {
	char base[300], rows[600], out[600], p[600];
	dm_error e = {0};
	mkroot(base, sizeof base, "domboot");
	snprintf(rows, sizeof rows, "%s/keep/rows", base);
	snprintf(out, sizeof out, "%s/out/analysis.json", base);
	snprintf(p, sizeof p, "%s/keep/domains.tsv", base);
	FILE* dt = fopen(p, "w");
	CHECK(dt != NULL);
	if (dt) {
		fprintf(dt, "1\talpha\n2\tbeta\n");
		fclose(dt);
	}
	dm_row r[50];
	for (uint32_t s = 0; s < 4; s++) {
		uint32_t fam = 1 + s % 2;
		for (int k = 0; k < 50; k++)
			mkrowc(&r[k], (s + 1) * 100 + k, s + 1, fam, fam == 1 ? 10 : 1000);
		CHECK(write_rows(rows, s + 1, r, 50, DM_SCHEMA, 0, 0, &e) == DM_OK);
	}
	CHECK(dm_analysis_run(rows, out, &e) == DM_OK);
	cJSON* j = load_json(out);
	CHECK(j != NULL);
	if (!j) return;
	cJSON* el =
		find_regime(cJSON_GetObjectItem(cJSON_GetObjectItem(j, "ladder"), "overall"), "oracle_std");
	cJSON* dm = el ? cJSON_GetObjectItem(cJSON_GetObjectItem(el, "aggregates"), "domain") : NULL;
	double want = (4096.0 / 10 + 4096.0 / 1000) / 2;
	CHECK(dm && num_of(dm, "domains") == 2 && num_of(dm, "units") == 2);
	CHECK(dm && close_to(num_of(dm, "value"), want));
	CHECK(dm && close_to(num_of(dm, "lo"), want) && close_to(num_of(dm, "hi"), want));
	cJSON_Delete(j);
}

// R11: a synthetic run stamps its JSON and writes its selector files under synthetic/, so the real
// analysis's files beside the JSON stay the real selector
static void test_synthetic_selector(void) {
	char base[300], rows[600], srows[600], out[600], sout[600], p[600], sp[600];
	dm_error e = {0};
	mkroot(base, sizeof base, "synsel");
	snprintf(rows, sizeof rows, "%s/keep/rows", base);
	snprintf(srows, sizeof srows, "%s/keep/synthetic/rows", base);
	snprintf(p, sizeof p, "%s/reports", base);
	CHECK(dm_mkdir_p(srows, &e) == DM_OK && dm_mkdir_p(p, &e) == DM_OK);
	snprintf(out, sizeof out, "%s/reports/analysis-real.json", base);
	snprintf(sout, sizeof sout, "%s/reports/analysis-synthetic-x.json", base);
	make_snaps(rows, 4, 800, &e);
	make_snaps(srows, 4, 800, &e);
	CHECK(dm_analysis_run(rows, out, &e) == DM_OK);
	snprintf(sp, sizeof sp, "%s/reports/selector.c", base);
	CHECK(access(sp, F_OK) == 0);
	CHECK(dm_write_file(sp, "sentinel\n", 9, &e) == DM_OK);
	CHECK(dm_analysis_run(srows, sout, &e) == DM_OK);
	char* t = slurp(sp);
	CHECK(t && !strcmp(t, "sentinel\n"));
	free(t);
	snprintf(p, sizeof p, "%s/reports/synthetic/selector.c", base);
	CHECK(access(p, F_OK) == 0);
	snprintf(p, sizeof p, "%s/reports/synthetic/selector.tree", base);
	CHECK(access(p, F_OK) == 0);
	cJSON* j = load_json(sout);
	CHECK(j != NULL);
	if (j) {
		CHECK(!strcmp(str_of(j, "population"), "synthetic"));
		CHECK(!strcmp(str_of(cJSON_GetObjectItem(j, "exports"), "c"), "synthetic/selector.c"));
		CHECK(strstr(str_of(j, "ladder_population"), "synthetic"));
		cJSON_Delete(j);
	}
	j = load_json(out);
	CHECK(j != NULL);
	if (j) {
		CHECK(*str_of(j, "population") && strcmp(str_of(j, "population"), "synthetic") != 0);
		CHECK(!strcmp(str_of(cJSON_GetObjectItem(j, "exports"), "c"), "selector.c"));
		cJSON_Delete(j);
	}
}

// the page-hash checkpoint of a two-snapshot chain: 3 changed pages, 4 unchanged, 2 zero pages
static void stats_line(FILE* fp, uint32_t snap, uint32_t parent, uint32_t chain) {
	fprintf(fp, "{\"snap\": %u, \"q\": 3, \"parent\": %u, \"chain\": %u, ", snap, parent, chain);
	fprintf(fp, "\"decode_ns_median\": [");
	for (int k = 0; k < DM_NPRED; k++) fprintf(fp, "%s10", k ? ", " : "");
	fprintf(fp, "]}\n");
}

// chain 1: root snapshot 1 (bin 77, 5 pages stored whole), child snapshot 2 (bin 77, 9 pages
// against it) and grandchild snapshot 3 (bin 78, 4 pages). Snapshot 4 has no stats line, so no
// chain.
static void test_checkpoints(void) {
	char base[300], rows[600], out[600], p[600];
	dm_error e = {0};
	mkroot(base, sizeof base, "ckpt");
	snprintf(rows, sizeof rows, "%s/keep/rows", base);
	snprintf(out, sizeof out, "%s/out/analysis.json", base);
	snprintf(p, sizeof p, "%s/keep/snap_stats.jsonl", base);
	FILE* st = fopen(p, "w");
	CHECK(st != NULL);
	if (st) {
		stats_line(st, 1, 0, 1);
		stats_line(st, 2, 1, 1);
		stats_line(st, 3, 2, 1);
		fclose(st);
	}
	dm_row r[9];
	for (int k = 0; k < 5; k++) {
		mkrowc(&r[k], 77, 1, 1, 3000);
		r[k].flags = DM_ROW_VERIFIED;
	}
	CHECK(write_rows(rows, 1, r, 5, DM_SCHEMA, 0, 0, &e) == DM_OK);
	for (int k = 0; k < 9; k++) {
		mkrowc(&r[k], 77, 2, 1, 3000);
		r[k].changed = k < 3 || k > 6 ? 5 : 0;
		if (k > 6) r[k].cost[DM_P_ZERO] = 4;
	}
	CHECK(write_rows(rows, 2, r, 9, DM_SCHEMA, 0, 0, &e) == DM_OK);
	for (int k = 0; k < 4; k++) {
		mkrowc(&r[k], 78, 3, 1, 3000);
		r[k].changed = 5;
	}
	CHECK(write_rows(rows, 3, r, 4, DM_SCHEMA, 0, 0, &e) == DM_OK);
	for (int k = 0; k < 2; k++) {
		mkrowc(&r[k], 79, 4, 1, 3000);
		r[k].changed = 5;
	}
	CHECK(write_rows(rows, 4, r, 2, DM_SCHEMA, 0, 0, &e) == DM_OK);
	CHECK(dm_analysis_run(rows, out, &e) == DM_OK);
	cJSON* j = load_json(out);
	CHECK(j != NULL);
	if (!j) return;
	cJSON* ck = cJSON_GetObjectItem(j, "checkpoints");
	CHECK(ck && cJSON_IsObject(ck));
	// root: 5 x (4096 + 32) page hash, 5 x 3000 derived, 5 x 4096 raw
	// child: 3 x (4096 + 32) + 4 x 32 page hash (zero pages free), 7 x 3000 + 2 x 4 derived
	// grandchild: 4 x (4096 + 32) page hash, 4 x 3000 derived, 4 x 4096 raw
	// chain: all three summed; increments are the two children alone
	CHECK(num_of(ck, "snapshots") == 3);
	CHECK(num_of(ck, "roots") == 1);
	CHECK(num_of(ck, "chains") == 1);
	CHECK(num_of(ck, "snapshots_without_chain") == 1);
	CHECK(num_of(ck, "pages") == 18);
	CHECK(num_of(ck, "raw_bytes") == 73728);
	CHECK(num_of(ck, "pagehash_bytes") == 49664);
	CHECK(num_of(ck, "derived_bytes") == 48008);
	CHECK(close_to(num_of(ck, "pagehash_expansion"), 73728.0 / 49664.0));
	CHECK(close_to(num_of(ck, "derived_expansion"), 73728.0 / 48008.0));
	CHECK(close_to(num_of(ck, "chain_median_pagehash_expansion"), 73728.0 / 49664.0));
	CHECK(close_to(num_of(ck, "chain_median_derived_expansion"), 73728.0 / 48008.0));
	cJSON* inc = cJSON_GetObjectItem(ck, "increments_only");
	CHECK(inc && cJSON_IsObject(inc));
	CHECK(num_of(inc, "snapshots") == 2);
	CHECK(num_of(inc, "raw_bytes") == 53248);
	CHECK(num_of(inc, "pagehash_bytes") == 29024);
	CHECK(num_of(inc, "derived_bytes") == 33008);
	CHECK(close_to(num_of(inc, "pagehash_expansion"), 53248.0 / 29024.0));
	CHECK(close_to(num_of(inc, "derived_expansion"), 53248.0 / 33008.0));
	CHECK(close_to(
		num_of(inc, "snapshot_median_derived_expansion"),
		(36864.0 / 21008.0 + 16384.0 / 12000.0) / 2.0
	));
	cJSON* m8 = cJSON_GetObjectItem(j, "m8");
	cJSON* b = cJSON_GetObjectItem(m8, "buckets");
	CHECK(num_of(m8, "pages") == 15);
	CHECK(num_of(b, "0") == 4);
	CHECK(num_of(b, "4-7") == 11);
	cJSON_Delete(j);
}

// M8 split by fuel gap, and the staged and fallback selector baselines
static void test_gap_and_staged(void) {
	char base[300], rows[600], out[600], p[600];
	dm_error e = {0};
	mkroot(base, sizeof base, "gap");
	snprintf(rows, sizeof rows, "%s/keep/rows", base);
	snprintf(out, sizeof out, "%s/out/analysis.json", base);
	dm_row r[40];
	for (uint32_t i = 0; i < 40; i++) {
		mkrow(&r[i], i, 1, i % 4, BEST[i % 3]);
		r[i].changed = i % 2 ? 0 : 4000;
	}
	write_rows(rows, 1, r, 40, DM_SCHEMA, 0, 0, &e);
	snprintf(p, sizeof p, "%s/keep/snap_stats.jsonl", base);
	FILE* st = fopen(p, "w");
	if (st) {
		fprintf(st, "{\"snap\": 1, \"q\": 3, \"fuel_gap\": 1048576, \"decode_ns_median\": [");
		for (int k = 0; k < DM_NPRED; k++) fprintf(st, "%s10", k ? ", " : "");
		fprintf(st, "]}\n");
		fclose(st);
	}
	CHECK(dm_analysis_run(rows, out, &e) == DM_OK);
	cJSON* j = load_json(out);
	CHECK(j != NULL);
	if (!j) return;
	cJSON* g = cJSON_GetObjectItem(j, "m8_by_fuel_gap");
	CHECK(cJSON_GetArraySize(g) == 1);
	cJSON* g0 = cJSON_GetArrayItem(g, 0);
	CHECK(num_of(g0, "fuel_gap_log2") == 20);
	cJSON* b = cJSON_GetObjectItem(cJSON_GetObjectItem(g0, "m8"), "buckets");
	CHECK(num_of(b, "0") == 20 && num_of(b, "2048-4095") == 20);
	cJSON* sel = cJSON_GetObjectItem(j, "selector");
	CHECK(
		cJSON_IsNumber(cJSON_GetObjectItem(sel, "validation_over_oracle_staged")) ||
		cJSON_IsNull(cJSON_GetObjectItem(sel, "validation_over_oracle_staged"))
	);
	CHECK(cJSON_GetObjectItem(sel, "validation_over_oracle_incremental_fallback") != NULL);
	cJSON_Delete(j);
}

int main(int argc, char** argv) {
	int slow = argc > 1 && !strcmp(argv[1], "slow");
	test_bootstrap_coverage();
	test_run_catalog();
	test_pareto();
	test_frozen();
	test_formats();
	test_init_block();
	test_frozen_mixed();
	test_root_pareto();
	test_aggregates();
	test_checkpoints();
	test_gap_and_staged();
	test_adapter_views();
	test_domain_bootstrap();
	test_synthetic_selector();
	if (slow) test_streaming();
	fprintf(
		stderr, "test_analysis: %d checks, %d failed%s\n", checks, fails,
		slow ? "" : " (fast gate; run with 'slow' for the streaming bound)"
	);
	return fails ? 1 : 0;
}
