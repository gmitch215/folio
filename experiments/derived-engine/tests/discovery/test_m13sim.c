#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "../../src/discovery/m13sim.h"
#include "../../src/pipeline/instr.h"
#include "../../src/pipeline/m13.h"
#include "../../vendor/cjson/cJSON.h"
#include "core_test.h"

static dm_sim_access acc(uint32_t p, int w) {
	dm_sim_access a = {.page = p, .write = (uint8_t) w};
	return a;
}

// every decode 2000 ns, a native read 1.5 ns, a direct read 10 ns, modeled work 1.5 ns per access
static dm_sim_costs costs(void) {
	dm_sim_costs c = {.base_ns = 1.5, .native_ns = 1.5, .direct_ns = 10};
	for (int i = 0; i < DM_NPRED; i++) c.decode_ns[i] = 2000;
	return c;
}

static void test_counts(void) {
	dm_sim_page pg[64];
	for (int i = 0; i < 64; i++)
		pg[i] = (dm_sim_page){.bytes = 512, .direct = 0, .pred = DM_P_ZERO};
	dm_sim_costs c = costs();
	dm_sim_row r;

	// 1 2 3 1 2 3 in two frames: LRU evicts the page each time, the oracle keeps one of them
	dm_sim_access cyc[] = {acc(1, 0), acc(2, 0), acc(3, 0), acc(1, 0), acc(2, 0), acc(3, 0)};
	CHECK(dm_m13sim_policy(cyc, 6, pg, 4, DM_SIM_LRU, 0, 2, &c, &r) == DM_OK);
	CHECK(r.materialisations == 6 && r.hits == 0);
	CHECK(dm_m13sim_policy(cyc, 6, pg, 4, DM_SIM_BELADY, 0, 2, &c, &r) == DM_OK);
	CHECK(r.materialisations == 4 && r.hits == 2);

	// 1 1 2 3 1 in two frames: LRU drops 1 at the 3, LFU keeps it (two uses against one)
	dm_sim_access fq[] = {acc(1, 0), acc(1, 0), acc(2, 0), acc(3, 0), acc(1, 0)};
	CHECK(dm_m13sim_policy(fq, 5, pg, 4, DM_SIM_LRU, 0, 2, &c, &r) == DM_OK);
	CHECK(r.materialisations == 4 && r.hits == 1);
	CHECK(dm_m13sim_policy(fq, 5, pg, 4, DM_SIM_LFU, 0, 2, &c, &r) == DM_OK);
	CHECK(r.materialisations == 3 && r.hits == 2);

	// the same 512 accesses over 64 pages in eight frames: sequential reuse hits, interleaved
	// misses
	static dm_sim_access seq[512], inter[512];
	for (uint32_t p = 0; p < 64; p++)
		for (uint32_t k = 0; k < 8; k++) seq[p * 8 + k] = acc(p, 0);
	for (uint32_t k = 0; k < 8; k++)
		for (uint32_t p = 0; p < 64; p++) inter[k * 64 + p] = acc(p, 0);
	CHECK(dm_m13sim_policy(seq, 512, pg, 64, DM_SIM_LRU, 0, 8, &c, &r) == DM_OK);
	CHECK(r.materialisations == 64 && r.hits == 448);
	CHECK(dm_m13sim_policy(inter, 512, pg, 64, DM_SIM_LRU, 0, 8, &c, &r) == DM_OK);
	CHECK(r.materialisations == 512 && r.hits == 0);
	CHECK(dm_m13sim_policy(inter, 512, pg, 64, DM_SIM_LRU, 0, 64, &c, &r) == DM_OK);
	CHECK(r.materialisations == 64);

	// expansion: two 512-byte pages, one of them resident as 4096 bytes: 8192 / (4096 + 512)
	dm_sim_page two[2] = {{512, 0, DM_P_ZERO}, {512, 0, DM_P_ZERO}};
	dm_sim_access four[] = {acc(0, 0), acc(0, 0), acc(0, 0), acc(0, 0)};
	CHECK(dm_m13sim_policy(four, 4, two, 2, DM_SIM_LRU, 0, 1, &c, &r) == DM_OK);
	CHECK(fabs(r.expansion - 8192.0 / 4608.0) < 1e-12);

	// overhead: one decode of 2000 ns over 4 accesses at 1.5 ns each is 2000 / 6
	CHECK(r.materialisations == 1 && fabs(r.overhead - 2000.0 / 6.0) < 1e-9);

	// a direct page read four times costs (10 - 1.5) per read over 6 ns of work
	dm_sim_page dp[2] = {{512, 1, DM_P_ZERO}, {512, 0, DM_P_ZERO}};
	CHECK(dm_m13sim_policy(four, 4, dp, 2, DM_SIM_LRU, DM_SIM_DIRECT, 1, &c, &r) == DM_OK);
	CHECK(r.direct_reads == 4 && r.materialisations == 0 && fabs(r.overhead - 34.0 / 6.0) < 1e-9);

	// reads of the direct page are served without a frame; a write takes one and pins it
	dm_sim_access dw[] = {acc(0, 0), acc(0, 0), acc(0, 1), acc(0, 0), acc(1, 0), acc(1, 0)};
	unsigned both = DM_SIM_DIRECT | DM_SIM_WRITE_NATIVE;
	CHECK(dm_m13sim_policy(dw, 6, dp, 2, DM_SIM_LRU, both, 1, &c, &r) == DM_OK);
	CHECK(r.direct_reads == 2 && r.materialisations == 2 && r.hits == 2 && r.overflow == 1);
	CHECK(r.writebacks == 0);
	// without the pin the written page is evicted and written back
	CHECK(dm_m13sim_policy(dw, 6, dp, 2, DM_SIM_LRU, DM_SIM_DIRECT, 1, &c, &r) == DM_OK);
	CHECK(r.direct_reads == 2 && r.materialisations == 2 && r.hits == 2 && r.overflow == 0);
	CHECK(r.writebacks == 1);

	// region leases: two regions of 16 pages, one lease at a time; every miss materialises 16 pages
	dm_sim_page reg[32];
	for (int i = 0; i < 32; i++) reg[i] = (dm_sim_page){512, 0, DM_P_ZERO};
	dm_sim_access rg[] = {acc(0, 0), acc(16, 0), acc(0, 0), acc(16, 0)};
	CHECK(dm_m13sim_policy(rg, 4, reg, 32, DM_SIM_REGION, 0, 16, &c, &r) == DM_OK);
	CHECK(r.materialisations == 64 && r.hits == 0);
	CHECK(fabs(r.expansion - 131072.0 / 73728.0) < 1e-12);

	// a page outside the table and zero frames are refused
	dm_sim_access bad[] = {acc(5, 0)};
	CHECK(dm_m13sim_policy(bad, 1, pg, 4, DM_SIM_LRU, 0, 1, &c, &r) == DM_EINVAL);
	CHECK(dm_m13sim_policy(cyc, 6, pg, 4, DM_SIM_LRU, 0, 0, &c, &r) == DM_EINVAL);
}

// a sampled miss is charged against the work of the accesses its sample stands for; before the fix
// the base held the sampled accesses only, so the overhead came out access_scale times too large
static void test_overhead_scale(void) {
	dm_sim_page pg[4];
	for (int i = 0; i < 4; i++) pg[i] = (dm_sim_page){.bytes = 512, .direct = 0, .pred = DM_P_ZERO};
	dm_sim_access cyc[] = {acc(1, 0), acc(2, 0), acc(3, 0), acc(1, 0), acc(2, 0), acc(3, 0)};
	dm_sim_costs c = costs();
	dm_sim_row r;

	// six misses of 2000 ns over six samples of 1.5 ns: 12000 / 9 against the sampled base
	CHECK(dm_m13sim_policy(cyc, 6, pg, 4, DM_SIM_LRU, 0, 2, &c, &r) == DM_OK);
	CHECK(fabs(r.overhead - 12000.0 / 9.0) < 1e-9 && fabs(r.overhead_upper - r.overhead) < 1e-9);

	// 64 real accesses a sample: the real base is 64 times larger, the upper bound stays
	c.access_scale = 64;
	CHECK(dm_m13sim_policy(cyc, 6, pg, 4, DM_SIM_LRU, 0, 2, &c, &r) == DM_OK);
	CHECK(fabs(r.overhead - 12000.0 / (9.0 * 64.0)) < 1e-9);
	CHECK(fabs(r.overhead_upper - 12000.0 / 9.0) < 1e-9);
	CHECK(fabs(r.overhead * 64.0 - r.overhead_upper) < 1e-9);
	CHECK(r.materialisations == 6);

	// the region policy goes through the same row
	dm_sim_page reg[32];
	for (int i = 0; i < 32; i++) reg[i] = (dm_sim_page){512, 0, DM_P_ZERO};
	dm_sim_access rg[] = {acc(0, 0), acc(16, 0), acc(0, 0), acc(16, 0)};
	CHECK(dm_m13sim_policy(rg, 4, reg, 32, DM_SIM_REGION, 0, 16, &c, &r) == DM_OK);
	CHECK(fabs(r.overhead * 64.0 - r.overhead_upper) < 1e-9 && r.overhead_upper > 0);

	// the budget pick runs on either figure: this row fits 5% on the real base only
	dm_sim_row rows[2] = {
		{.overhead = 0.04, .overhead_upper = 2.56, .expansion = 2.0},
		{.overhead = 0.01, .overhead_upper = 0.64, .expansion = 1.5}
	};
	CHECK(dm_m13sim_pick(rows, 2, 0.05) == 0);
	CHECK(dm_m13sim_pick_upper(rows, 2, 0.05) == -1);
	CHECK(dm_m13sim_pick_upper(rows, 2, 1.0) == 1);
}

static void test_pick(void) {
	dm_sim_row rows[3] = {
		{.overhead = 0.04, .expansion = 2.0},
		{.overhead = 0.06, .expansion = 3.0},
		{.overhead = 0.30, .expansion = 9.0},
	};
	CHECK(dm_m13sim_pick(rows, 3, 0.05) == 0);
	CHECK(dm_m13sim_pick(rows, 3, 0.10) == 1);
	CHECK(dm_m13sim_pick(rows, 3, 0.25) == 1);
	CHECK(dm_m13sim_pick(rows, 3, 0.01) == -1);
	CHECK(dm_m13sim_pick(rows, 0, 0.25) == -1);
}

// a counter image of the full size with the given cells poked in; the file is sparse
static FILE* image(const char* path) {
	FILE* f = fopen(path, "w+b");
	if (!f) {
		perror(path);
		exit(2);
	}
	fseek(f, (long) DM_INSTR_BYTES - 1, SEEK_SET);
	fputc(0, f);
	return f;
}

static void put(FILE* f, uint64_t off, uint64_t v, int n) {
	uint8_t b[8];
	for (int i = 0; i < n; i++) b[i] = (uint8_t) (v >> (8 * i));
	fseek(f, (long) off, SEEK_SET);
	fwrite(b, 1, (size_t) n, f);
}

// boundaries 1 to 3 of workload w; with_loss adds a fourth one past the ring
static void write_workload(const char* keep, unsigned w, int with_loss) {
	char dir[1024], p[1200];
	snprintf(dir, sizeof dir, "%s/m13/counters/w%u", keep, w);
	dm_error e;
	CHECK(dm_mkdir_p(dir, &e) == DM_OK);
	const char* names[3] = {"start", "mid", "end"};
	for (int k = 0; k < 3; k++) {
		snprintf(p, sizeof p, "%s/%04d-%s-counters.bin", dir, k + 1, names[k]);
		FILE* f = image(p);
		if (k == 1) {
			put(f, DM_INSTR_TICK, 10, 8);
			put(f, DM_INSTR_HEAD, 3, 8);
			put(f, DM_INSTR_HDR, 2, 8);
			put(f, DM_INSTR_READS + 8 * 5, 4, 8);
			put(f, DM_INSTR_READS + 8 * 9, 6, 8);
			put(f, DM_INSTR_WRITES + 8 * 5, 2, 8);
			put(f, DM_INSTR_SITES, 7, 8);
			put(f, DM_INSTR_SITES + 8, 3, 8);
			put(f, DM_INSTR_TRACE, 5, 4);
			put(f, DM_INSTR_TRACE + 4, 9, 4);
			put(f, DM_INSTR_TRACE + 8, 5 | 0x80000000u, 4);
		}
		if (k == 2) {
			put(f, DM_INSTR_TICK, 25, 8);
			put(f, DM_INSTR_HEAD, 6, 8);
			put(f, DM_INSTR_HDR, 2, 8);
			put(f, DM_INSTR_READS + 8 * 5, 4, 8);
			put(f, DM_INSTR_READS + 8 * 9, 6, 8);
			put(f, DM_INSTR_READS + 8 * 12, 5, 8);
			put(f, DM_INSTR_WRITES + 8 * 5, 18, 8);
			put(f, DM_INSTR_SITES, 11, 8);
			put(f, DM_INSTR_SITES + 8, 3, 8);
			put(f, DM_INSTR_TRACE + 12, 12, 4);
			put(f, DM_INSTR_TRACE + 16, 5 | 0x80000000u, 4);
			put(f, DM_INSTR_TRACE + 20, 9, 4);
		}
		fclose(f);
	}
	if (!with_loss) return;
	// the fourth boundary is CAP + 4 samples on: the window keeps the last CAP samples and drops 4
	snprintf(p, sizeof p, "%s/%04d-%s-counters.bin", dir, 4, "late");
	FILE* f = image(p);
	put(f, DM_INSTR_TICK, 25 + DM_INSTR_TRACE_CAP + 4, 8);
	put(f, DM_INSTR_HEAD, 6 + DM_INSTR_TRACE_CAP + 4, 8);
	put(f, DM_INSTR_HDR, 2, 8);
	put(f, DM_INSTR_READS + 8 * 5, 4, 8);
	put(f, DM_INSTR_READS + 8 * 9, 6, 8);
	put(f, DM_INSTR_READS + 8 * 12, 5, 8);
	put(f, DM_INSTR_WRITES + 8 * 5, 18, 8);
	put(f, DM_INSTR_SITES, 11, 8);
	put(f, DM_INSTR_SITES + 8, 3, 8);
	fclose(f);
}

static cJSON* read_json(const char* path) {
	dm_buf b = {0};
	CHECK(dm_read_file(path, &b, 1 << 22, NULL) == DM_OK);
	cJSON* j = b.p ? cJSON_ParseWithLength((const char*) b.p, b.n) : NULL;
	dm_buf_free(&b);
	return j;
}

static double num(const cJSON* o, const char* k) {
	const cJSON* x = cJSON_GetObjectItemCaseSensitive(o, k);
	return cJSON_IsNumber(x) ? x->valuedouble : NAN;
}

static void write_costs(const char* path) {
	FILE* f = fopen(path, "w");
	CHECK(f != NULL);
	if (!f) return;
	fprintf(
		f, "{\"get_ns_median\":{\"raw\":1.5,\"direct_sparse_k300\":10},"
		   "\"full_decode_ns_median\":{"
	);
	const char* names[DM_NPRED] = {"zero",  "const", "module",  "temporal", "tdelta",
								   "match", "lut",   "stride1", "stridec",  "up",
								   "med",   "w32",   "w64",     "zstd1",    "raw"};
	for (int i = 0; i < DM_NPRED; i++) fprintf(f, "%s\"%s\":2000", i ? "," : "", names[i]);
	fprintf(f, "}}");
	fclose(f);
}

static void write_classes(const char* path) {
	FILE* f = fopen(path, "wb");
	CHECK(f != NULL);
	if (!f) return;
	for (int p = 0; p < 16; p++) {
		uint8_t r[8] = {0, 2, 0, 0, 0, 0, 0, 0}; // 512 bytes, not direct, zero predictor
		fwrite(r, 1, 8, f);
	}
	fclose(f);
}

static void test_workload(void) {
	char root[512], keep[600], dir[1024], path[1200], classes[1200], report[1200];
	make_root(root, sizeof root);
	snprintf(keep, sizeof keep, "%s/keep", root);
	dm_error e;
	CHECK(dm_mkdir_p(keep, &e) == DM_OK);

	// a single boundary cannot give a window
	snprintf(dir, sizeof dir, "%s/m13/counters/w1", keep);
	CHECK(dm_mkdir_p(dir, &e) == DM_OK);
	snprintf(path, sizeof path, "%s/0001-only-counters.bin", dir);
	fclose(image(path));
	CHECK(dm_m13sim_workload(keep, 1, NULL, NULL, 0, &e) == DM_EINVAL);

	write_workload(keep, 7, 0);
	CHECK(dm_m13sim_workload(keep, 7, NULL, NULL, 0, &e) == DM_OK);
	snprintf(path, sizeof path, "%s/m13/sim/7.json", keep);
	cJSON* j = read_json(path);
	CHECK(j != NULL);
	if (j) {
		CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "simulated")));
		CHECK(num(j, "accesses") == 25 && num(j, "samples") == 6);
		const cJSON* w = cJSON_GetObjectItemCaseSensitive(j, "windows");
		CHECK(cJSON_GetArraySize(w) == 2);
		const cJSON *w0 = cJSON_GetArrayItem(w, 0), *w1 = cJSON_GetArrayItem(w, 1);
		// window 1: pages 5 and 9 touched, page 5 written twice, both sites counted, 10 accesses
		CHECK(num(w0, "accesses") == 10 && num(w0, "pages_touched") == 2);
		CHECK(num(w0, "pages_written") == 1);
		CHECK(num(w0, "max_page_writes") == 2 && num(w0, "sites_active") == 2);
		CHECK(fabs(num(w0, "top8_site_share") - 1.0) < 1e-12);
		CHECK(cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(w0, "pages_entering")));
		// window 2: page 12 enters, page 9 leaves, page 5 takes 16 writes (one burst)
		CHECK(num(w1, "accesses") == 15 && num(w1, "pages_touched") == 2);
		CHECK(num(w1, "pages_entering") == 1 && num(w1, "pages_leaving") == 1);
		CHECK(num(w1, "pages_written") == 1 && num(w1, "max_page_writes") == 16);
		CHECK(num(w1, "burst_pages") == 1);
		CHECK(num(w1, "sites_active") == 1);
		const cJSON* s = cJSON_GetObjectItemCaseSensitive(j, "summary");
		CHECK(num(s, "trace_samples") == 6 && num(s, "distinct_pages") == 3);
		// the reuse distances of 5 9 5 12 5 9 are 1, 1 and 2 pages: three cold, three in bucket 1
		const cJSON* rj = cJSON_GetObjectItemCaseSensitive(j, "reuse");
		CHECK(num(rj, "cold") == 3);
		const cJSON* hb = cJSON_GetObjectItemCaseSensitive(rj, "log2_buckets");
		CHECK(cJSON_GetArrayItem(hb, 0)->valuedouble == 0);
		CHECK(cJSON_GetArrayItem(hb, 1)->valuedouble == 3);
		CHECK(cJSON_GetObjectItemCaseSensitive(s, "policies") != NULL);
		cJSON_Delete(j);
	}

	// with a class table and the report's costs the grid runs: 52 rows, the first is LRU at 1/64
	snprintf(classes, sizeof classes, "%s/classes.bin", keep);
	snprintf(report, sizeof report, "%s/report.json", keep);
	write_classes(classes);
	write_costs(report);
	CHECK(dm_m13sim_workload(keep, 7, classes, report, 0, &e) == DM_OK);
	snprintf(path, sizeof path, "%s/m13/sim/7.json", keep);
	j = read_json(path);
	CHECK(j != NULL);
	if (j) {
		const cJSON* pols = cJSON_GetObjectItemCaseSensitive(j, "policies");
		CHECK(cJSON_GetArraySize(pols) == 52);
		const cJSON* p0 = cJSON_GetArrayItem(pols, 0);
		// one frame: every access of 5 9 5 12 5 9 misses, scaled by 64 samples per count
		CHECK(num(p0, "materialisations_est") == 6 * 64 && num(p0, "hits_est") == 0);
		CHECK(num(p0, "frames") == 1);
		const cJSON* sum = cJSON_GetObjectItemCaseSensitive(j, "summary");
		const cJSON* best = cJSON_GetObjectItemCaseSensitive(sum, "best");
		CHECK(best != NULL && cJSON_HasObjectItem(best, "overhead_5pct"));
		CHECK(cJSON_HasObjectItem(best, "overhead_10pct"));
		CHECK(cJSON_HasObjectItem(best, "overhead_25pct"));
		CHECK(cJSON_HasObjectItem(
			cJSON_GetObjectItemCaseSensitive(sum, "best_upper"), "overhead_5pct"
		));
		// every row carries both figures; the real-count one is the sampled one over the 64
		// accesses a sample stands for
		const cJSON* cj = cJSON_GetObjectItemCaseSensitive(j, "costs");
		CHECK(num(cj, "access_scale") == DM_INSTR_SAMPLE_EVERY);
		for (int i = 0; i < cJSON_GetArraySize(pols); i++) {
			const cJSON* row = cJSON_GetArrayItem(pols, i);
			CHECK(
				fabs(num(row, "overhead") * DM_INSTR_SAMPLE_EVERY - num(row, "overhead_upper")) <=
				1e-9 * (1 + num(row, "overhead_upper"))
			);
		}
		cJSON_Delete(j);
	}

	// the late boundary loses samples: the trace restarts at its ring, which holds CAP samples
	write_workload(keep, 8, 1);
	CHECK(dm_m13sim_workload(keep, 8, NULL, NULL, 0, &e) == DM_OK);
	snprintf(path, sizeof path, "%s/m13/sim/8.json", keep);
	j = read_json(path);
	CHECK(j != NULL);
	if (j) {
		const cJSON* tj = cJSON_GetObjectItemCaseSensitive(j, "trace");
		CHECK(num(tj, "windows_with_loss") == 1);
		CHECK(num(tj, "samples") == DM_INSTR_TRACE_CAP);
		const cJSON* w = cJSON_GetObjectItemCaseSensitive(j, "windows");
		CHECK(num(cJSON_GetArrayItem(w, 2), "lost_samples") == 4);
		cJSON_Delete(j);
	}

	// the command: argv[1] is simulate, the workload follows, flags need their values
	char *ok[] = {"m13", "simulate", "7"}, *bad_flag[] = {"m13", "simulate", "7", "--report"};
	char* no_report[] = {"m13", "simulate", "7", "--classes", classes};
	CHECK(dm_m13_simulate_main(3, ok) == 0);
	CHECK(dm_m13_simulate_main(2, ok) == 1);
	CHECK(dm_m13_simulate_main(4, bad_flag) == 1);
	CHECK(dm_m13_simulate_main(5, no_report) == 1);

	// the M13 report carries each workload's summary under simulation
	snprintf(path, sizeof path, "%s/m13/report-test.json", keep);
	CHECK(dm_m13_analysis_run(keep, path, &e) == DM_OK);
	j = read_json(path);
	CHECK(j != NULL);
	if (j) {
		const cJSON* sim = cJSON_GetObjectItemCaseSensitive(j, "simulation");
		CHECK(cJSON_HasObjectItem(sim, "7") && cJSON_HasObjectItem(sim, "8"));
		const cJSON* s8 = cJSON_GetObjectItemCaseSensitive(sim, "8");
		CHECK(num(s8, "trace_samples") == DM_INSTR_TRACE_CAP);
		cJSON_Delete(j);
	}
}

// the daemon's pass: workloads with a class table get policies, one boundary is skipped, an up to
// date simulation is left alone, a newer class table brings it back
static void test_refresh(void) {
	char root[512], keep[600], dir[1024], path[1200], cls[1200], report[1200];
	make_root(root, sizeof root);
	snprintf(keep, sizeof keep, "%s/keep", root);
	dm_error e;
	snprintf(dir, sizeof dir, "%s/m13/counters/w1", keep);
	CHECK(dm_mkdir_p(dir, &e) == DM_OK);
	snprintf(path, sizeof path, "%s/0001-only-counters.bin", dir);
	fclose(image(path));
	write_workload(keep, 7, 0);
	snprintf(dir, sizeof dir, "%s/m13/classes", keep);
	CHECK(dm_mkdir_p(dir, &e) == DM_OK);
	snprintf(cls, sizeof cls, "%s/w7.bin", dir);
	write_classes(cls);
	snprintf(report, sizeof report, "%s/report.json", keep);
	write_costs(report);
	int ran, skipped, failed;
	CHECK(dm_m13sim_refresh(keep, report, &ran, &skipped, &failed, &e) == DM_OK);
	CHECK(ran == 1 && skipped == 1 && failed == 0);
	snprintf(path, sizeof path, "%s/m13/sim/7.json", keep);
	cJSON* j = read_json(path);
	CHECK(j && cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(j, "policies")) == 52);
	cJSON_Delete(j);
	CHECK(dm_m13sim_refresh(keep, report, &ran, &skipped, &failed, &e) == DM_OK && ran == 0);
	struct timeval tv[2];
	gettimeofday(&tv[0], NULL);
	tv[0].tv_sec += 10;
	tv[1] = tv[0];
	CHECK(utimes(cls, tv) == 0);
	CHECK(dm_m13sim_refresh(keep, report, &ran, &skipped, &failed, &e) == DM_OK && ran == 1);
	// a simulation an older version wrote is redone even when it is newer than its inputs
	snprintf(path, sizeof path, "%s/m13/sim/7.json", keep);
	const char* old_sim = "{\"version\":1,\"policies\":[]}";
	CHECK(dm_write_file(path, old_sim, strlen(old_sim), &e) == DM_OK);
	tv[0].tv_sec += 10;
	tv[1] = tv[0];
	CHECK(utimes(path, tv) == 0);
	CHECK(dm_m13sim_refresh(keep, report, &ran, &skipped, &failed, &e) == DM_OK && ran == 1);
	j = read_json(path);
	CHECK(
		j &&
		cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(j, "version")) == DM_M13SIM_VERSION
	);
	cJSON_Delete(j);
	tv[0].tv_sec += 10;
	tv[1] = tv[0];
	CHECK(utimes(path, tv) == 0);
	CHECK(dm_m13sim_refresh(keep, report, &ran, &skipped, &failed, &e) == DM_OK && ran == 0);
	// no counters at all is not an error
	snprintf(path, sizeof path, "%s/empty", root);
	CHECK(
		dm_m13sim_refresh(path, report, &ran, &skipped, &failed, &e) == DM_OK &&
		ran + skipped + failed == 0
	);
	char* all_bad[] = {"m13", "simulate", "all"};
	CHECK(dm_m13_simulate_main(3, all_bad) == 1);
}

int main(void) {
	test_counts();
	test_pick();
	test_overhead_scale();
	test_workload();
	test_refresh();
	return t_done("test_m13sim");
}
