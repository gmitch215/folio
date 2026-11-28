#include "../../src/pipeline/instr.h"
#include "../../src/pipeline/m13.h"
#include "../../vendor/cjson/cJSON.h"
#include "core_test.h"

#include <math.h>

static uint64_t rs = 0x2545F4914F6CDD1Dull;

static uint32_t rnd(void) {
	rs ^= rs << 13;
	rs ^= rs >> 7;
	rs ^= rs << 17;
	return (uint32_t) (rs >> 11);
}

static void put_word(uint8_t* p, int j, int w, uint64_t v) {
	for (int s = 0; s < w; s++) p[j * w + s] = (uint8_t) (v >> (8 * s));
}

// decode equals the page (dead bytes 0) and every offset reads back through dm_da_get
static int round_trip(const dm_da_plan* pl, const uint8_t* page, const uint8_t* live) {
	dm_buf e = {0};
	uint8_t d[DM_PAGE];
	int ok = dm_da_encode(pl, page, live, &e) == DM_OK && e.n == (size_t) pl->cost &&
			 dm_da_decode(e.p, e.n, live, d) == DM_OK;
	for (uint32_t i = 0; ok && i < DM_PAGE; i++) {
		uint8_t v = 0xEE;
		uint8_t want = live && !live[i] ? 0 : page[i];
		ok = d[i] == want && dm_da_get(e.p, e.n, live, i, &v) == DM_OK && v == want;
	}
	dm_buf_free(&e);
	return ok;
}

static void test_planted(void) {
	uint8_t pg[DM_PAGE];
	dm_da_plan pl;
	// affine u32 words: 1000 + 7j, no exceptions: header 4 + a and b 8
	for (int j = 0; j < 1024; j++) put_word(pg, j, 4, 1000u + 7u * (uint32_t) j);
	CHECK(dm_da_plan_page(DM_DA_AFFINE, pg, NULL, &pl) == DM_OK);
	CHECK(pl.w == 4 && pl.k == 0 && pl.cost == 12 && pl.p[0] == 7 && pl.p[1] == 1000);
	CHECK(round_trip(&pl, pg, NULL));
	// five byte exceptions: the 32-byte sparse tier
	for (int e = 0; e < 5; e++) pg[100 + 37 * e] ^= 0xFF;
	CHECK(dm_da_plan_page(DM_DA_AFFINE, pg, NULL, &pl) == DM_OK);
	CHECK(pl.k == 5 && pl.cost == 4 + 8 + 32);
	CHECK(round_trip(&pl, pg, NULL));
	// 1000 exceptions: the bitmap layout, read through the superblock counts
	for (int j = 0; j < 1024; j++) put_word(pg, j, 4, 1000u + 7u * (uint32_t) j);
	// every byte of the first 250 words: the vote still sees 774 intact words
	for (int e = 0; e < 1000; e++) pg[e] ^= 0x5A;
	CHECK(dm_da_plan_page(DM_DA_AFFINE, pg, NULL, &pl) == DM_OK);
	CHECK(pl.k == 1000 && pl.cost == 4 + 8 + 2048);
	CHECK(round_trip(&pl, pg, NULL));

	// quadratic u64: 3 + 5j + 2 j(j-1)/2
	for (int j = 0; j < 512; j++)
		put_word(pg, j, 8, 3u + 5u * (uint64_t) j + (uint64_t) j * (uint64_t) (j - 1));
	CHECK(dm_da_plan_page(DM_DA_QUAD, pg, NULL, &pl) == DM_OK);
	CHECK(pl.k == 0 && pl.cost == 4 + 24);
	CHECK(round_trip(&pl, pg, NULL));
	CHECK(dm_da_plan_page(DM_DA_AFFINE, pg, NULL, &pl) == DM_OK && pl.cost > 28);

	// period 12
	uint8_t tab[12];
	for (int r = 0; r < 12; r++) tab[r] = (uint8_t) rnd();
	for (int i = 0; i < DM_PAGE; i++) pg[i] = tab[i % 12];
	CHECK(dm_da_plan_page(DM_DA_PERIOD, pg, NULL, &pl) == DM_OK);
	CHECK(pl.w == 12 && pl.k == 0 && pl.cost == 4 + 12);
	CHECK(round_trip(&pl, pg, NULL));

	// index xor a constant at u16
	for (int j = 0; j < 2048; j++) put_word(pg, j, 2, (uint64_t) j ^ 0xABCD);
	CHECK(dm_da_plan_page(DM_DA_XORI, pg, NULL, &pl) == DM_OK);
	CHECK(pl.w == 2 && pl.k == 0 && pl.cost == 4 + 2);
	CHECK(round_trip(&pl, pg, NULL));
}

static void test_adversarial(void) {
	uint8_t pg[DM_PAGE];
	for (int i = 0; i < DM_PAGE; i++) pg[i] = (uint8_t) rnd();
	for (int k = 0; k < DM_DA_N; k++) {
		dm_da_plan pl;
		CHECK(dm_da_plan_page(k, pg, NULL, &pl) == DM_OK);
		CHECK(pl.cost == DM_PAGE + 4);
		dm_buf e = {0};
		CHECK(dm_da_encode(&pl, pg, NULL, &e) == DM_EINVAL);
		dm_buf_free(&e);
	}
}

static void test_liveness(void) {
	uint8_t pg[DM_PAGE], live[DM_PAGE];
	for (int j = 0; j < 1024; j++) put_word(pg, j, 4, 5u * (uint32_t) j);
	memset(live, 1, sizeof live);
	// garbage in a dead range costs nothing and decodes to 0
	for (int i = 2000; i < 2600; i++) {
		pg[i] = (uint8_t) rnd();
		live[i] = 0;
	}
	dm_da_plan pl;
	CHECK(dm_da_plan_page(DM_DA_AFFINE, pg, live, &pl) == DM_OK);
	CHECK(pl.k == 0 && pl.cost == 12);
	CHECK(round_trip(&pl, pg, live));
}

static void test_malformed(void) {
	uint8_t pg[DM_PAGE], d[DM_PAGE], v;
	for (int i = 0; i < DM_PAGE; i++) pg[i] = (uint8_t) (i % 7);
	dm_da_plan pl;
	CHECK(dm_da_plan_page(DM_DA_PERIOD, pg, NULL, &pl) == DM_OK && pl.cost < DM_PAGE);
	dm_buf e = {0};
	CHECK(dm_da_encode(&pl, pg, NULL, &e) == DM_OK);
	CHECK(dm_da_decode(e.p, e.n - 1, NULL, d) == DM_EINVAL);
	CHECK(dm_da_get(e.p, e.n, NULL, DM_PAGE, &v) == DM_EINVAL);
	e.p[0] = 0xD7;
	CHECK(dm_da_decode(e.p, e.n, NULL, d) == DM_EINVAL);
	e.p[0] = DM_DA_TAG | DM_DA_PERIOD;
	e.p[1] = 1;
	CHECK(dm_da_decode(e.p, e.n, NULL, d) == DM_EINVAL);
	dm_buf_free(&e);
	CHECK(dm_da_plan_page(DM_DA_N, pg, NULL, &pl) == DM_EINVAL);
}

// the exact tiers are random access: dm_exact_get agrees with dm_codec_decode at every offset
static void test_exact_get(void) {
	uint8_t page[DM_PAGE], mod[DM_PAGE], par[DM_PAGE], lut[256], live[DM_PAGE];
	for (int i = 0; i < DM_PAGE; i++) {
		mod[i] = (uint8_t) rnd();
		par[i] = (uint8_t) rnd();
		live[i] = (i / 64) % 5 != 0;
	}
	for (int i = 0; i < 256; i++) lut[i] = (uint8_t) (255 - i);
	dm_mem pmem = {0};
	CHECK(dm_mem_init(&pmem, 2 * DM_PAGE) == DM_OK);
	uint8_t* pp = dm_mem_page_rw(&pmem, 1);
	CHECK(pp != NULL);
	if (pp) memcpy(pp, par, DM_PAGE);
	static const int preds[] = {DM_P_ZERO,     DM_P_CONST, DM_P_MODULE,
								DM_P_TEMPORAL, DM_P_LUT,   DM_P_MATCH};
	for (int t = 0; t < 6; t++) {
		int p = preds[t];
		for (int ks = 0; ks < 3; ks++) {
			int nexc = ks == 0 ? 0 : ks == 1 ? 40 : 900;
			dm_codec_ctx c = {0};
			c.module = mod;
			c.parent = par;
			c.lut = lut;
			c.lag_c = 1;
			c.parent_mem = &pmem;
			c.page = 1;
			c.match_off = 0;
			c.live = ks == 2 ? live : NULL;
			for (int i = 0; i < DM_PAGE; i++) {
				switch (p) {
					case DM_P_ZERO: page[i] = 0; break;
					case DM_P_CONST: page[i] = 9; break;
					case DM_P_MODULE: page[i] = mod[i]; break;
					case DM_P_LUT: page[i] = lut[par[i]]; break;
					default: page[i] = par[i];
				}
			}
			if (p != DM_P_ZERO && p != DM_P_CONST)
				for (int e = 0; e < nexc; e++) page[(e * 3 + 1) % DM_PAGE] ^= 0x33;
			if (dm_codec_cost(p, page, &c) >= DM_PAGE + 4) continue;
			dm_buf enc = {0};
			uint8_t d[DM_PAGE];
			int ok = dm_codec_encode(p, page, &c, &enc) == DM_OK &&
					 dm_codec_decode(p, enc.p, enc.n, &c, d) == DM_OK;
			CHECK(ok);
			for (uint32_t i = 0; ok && i < DM_PAGE; i++) {
				uint8_t v = 0xEE;
				ok = dm_exact_get(p, enc.p, enc.n, &c, i, &v) == DM_OK && v == d[i];
			}
			CHECK(ok);
			dm_buf_free(&enc);
		}
	}
	dm_mem_free(&pmem);
}

static void test_snapshot(void) {
	dm_mem m = {0};
	CHECK(dm_mem_init(&m, 4 * DM_PAGE) == DM_OK);
	uint8_t *p1 = dm_mem_page_rw(&m, 1), *p2 = dm_mem_page_rw(&m, 2);
	CHECK(p1 && p2);
	if (!p1 || !p2) return;
	for (int j = 0; j < 1024; j++) put_word(p1, j, 4, 64u + 16u * (uint32_t) j);
	for (int i = 0; i < DM_PAGE; i++) p2[i] = (uint8_t) rnd();
	dm_row rows[3];
	memset(rows, 0, sizeof rows);
	for (int i = 0; i < 3; i++) {
		rows[i].snap_id = 7;
		rows[i].page = (uint32_t) i;
		rows[i].live = DM_PAGE;
		for (int k = 0; k < DM_NPRED; k++) rows[i].cost[k] = DM_PAGE + 4;
	}
	rows[0].best = DM_P_ZERO;
	rows[0].cost[DM_P_ZERO] = 4;
	rows[1].best = DM_P_W32;
	rows[1].cost[DM_P_W32] = 300;
	rows[2].best = DM_P_RAW;
	dm_m13_rec recs[3];
	dm_m13_stats st;
	dm_error err = {0};
	CHECK(dm_m13_snapshot(&m, NULL, rows, 3, 1, recs, &st, &err) == DM_OK);
	CHECK(st.pages == 3 && st.planned == 2 && st.wins == 1 && st.verify_failures == 0);
	CHECK(st.best[DM_DA_AFFINE] == 1);
	CHECK(recs[0].cost[DM_DA_AFFINE] == DM_PAGE + 4);
	CHECK(recs[1].page == 1 && recs[1].cost[DM_DA_AFFINE] == 12 && recs[1].w[DM_DA_AFFINE] == 4);
	CHECK(recs[2].cost[DM_DA_AFFINE] == DM_PAGE + 4 && recs[2].cost[DM_DA_PERIOD] == DM_PAGE + 4);
	// a dead range from the allocator map does not count against the plan
	uint64_t rg[1][2] = {{DM_PAGE + 100, DM_PAGE + 300}};
	for (int i = 100; i < 300; i++) p1[i] = (uint8_t) rnd();
	dm_alloc_map am;
	memset(&am, 0, sizeof am);
	snprintf(am.family, sizeof am.family, "dlmalloc");
	am.nranges = 1;
	am.ranges = rg;
	CHECK(dm_m13_snapshot(&m, &am, rows, 3, 1, recs, &st, &err) == DM_OK);
	CHECK(recs[1].cost[DM_DA_AFFINE] == 12);
	dm_mem_free(&m);
}

// writes rows and sidecars for a two-snapshot chain and checks the report's classes and policies
static void test_report(void) {
	char root[512];
	make_root(root, sizeof root);
	char keep[600], d1[700], d2[700], p[800];
	snprintf(keep, sizeof keep, "%s/keep", root);
	snprintf(d1, sizeof d1, "%s/rows", keep);
	snprintf(d2, sizeof d2, "%s/m13/rows", keep);
	CHECK(dm_mkdir_p(d1, NULL) == DM_OK && dm_mkdir_p(d2, NULL) == DM_OK);
	snprintf(p, sizeof p, "%s/snap_stats.jsonl", keep);
	const char* stats = "{\"snap\":10,\"q\":3,\"parent\":0,\"decode_ns_median\":[1,1,1,1,1,1,1,1,1,"
						"1,1,4000,1,9000,1],"
						"\"stats\":{\"live_pages\":4}}\n{\"snap\":11,\"q\":3,\"parent\":10,"
						"\"decode_ns_median\":[1,1,1,1,1,1,1,1,1,1,1,4000,1,9000,1],"
						"\"stats\":{\"live_pages\":4}}\n";
	CHECK(dm_write_file(p, stats, strlen(stats), NULL) == DM_OK);
	for (int s = 0; s < 2; s++) {
		dm_row rows[4];
		dm_m13_rec side[4];
		memset(rows, 0, sizeof rows);
		memset(side, 0, sizeof side);
		for (int i = 0; i < 4; i++) {
			rows[i].snap_id = (uint32_t) (10 + s);
			rows[i].page = (uint32_t) i;
			rows[i].family = 3;
			rows[i].live = DM_PAGE;
			rows[i].changed = s ? 0 : 0xFFFF;
			for (int k = 0; k < DM_NPRED; k++) rows[i].cost[k] = DM_PAGE + 4;
			side[i].page = (uint32_t) i;
			for (int k = 0; k < DM_DA_N; k++) side[i].cost[k] = DM_PAGE + 4;
		}
		// page 0 zero, page 1 w32 (seq, reads the page before), page 2 zstd only, page 3 an affine
		// plan
		rows[0].cost[DM_P_ZERO] = 4;
		rows[1].cost[DM_P_W32] = 100;
		rows[2].cost[DM_P_ZSTD1] = 1000;
		rows[3].cost[DM_P_W32] = 200;
		side[3].cost[DM_DA_AFFINE] = 12;
		side[3].w[DM_DA_AFFINE] = 4;
		if (s) rows[1].cost[DM_P_TEMPORAL] = 20;
		dm_buf b = {0};
		uint32_t h[4] = {0x31574f52u, DM_SCHEMA, sizeof(dm_row), 4};
		dm_buf_put(&b, "DMROWS01", 8);
		dm_buf_put(&b, h, sizeof h);
		dm_buf_put(&b, rows, sizeof rows);
		snprintf(p, sizeof p, "%s/%d.bin", d1, 10 + s);
		CHECK(dm_write_file(p, b.p, b.n, NULL) == DM_OK);
		dm_buf_free(&b);
		uint32_t hs[4] = {DM_M13_VERSION, sizeof(dm_m13_rec), 4, 4};
		dm_buf_put(&b, "DMM13R01", 8);
		dm_buf_put(&b, hs, sizeof hs);
		dm_buf_put(&b, side, sizeof side);
		snprintf(p, sizeof p, "%s/%d.bin", d2, 10 + s);
		CHECK(dm_write_file(p, b.p, b.n, NULL) == DM_OK);
		dm_buf_free(&b);
	}
	// a test-split snapshot (stats, rows all split 2) and a validation snapshot with no stats line
	{
		char vd[700];
		snprintf(vd, sizeof vd, "%s/rows-validation", keep);
		CHECK(dm_mkdir_p(vd, NULL) == DM_OK);
		snprintf(p, sizeof p, "%s/snap_stats.jsonl", keep);
		FILE* sf = fopen(p, "a");
		CHECK(sf != NULL);
		if (sf) {
			fputs(
				"{\"snap\":12,\"q\":3,\"parent\":0,\"decode_ns_median\":[1,1,1,1,1,1,1,1,1,1,1,1,1,"
				"1,1],"
				"\"stats\":{\"live_pages\":1}}\n",
				sf
			);
			// an adapter snapshot at q 4: ladder 5, so it is in live_adapters and not in
			// live_q3_corpus
			fputs(
				"{\"snap\":13,\"q\":4,\"ladder\":5,\"parent\":0,\"decode_ns_median\":"
				"[1,1,1,1,1,1,1,1,1,1,1,1,1,1,1],\"stats\":{\"live_pages\":1}}\n",
				sf
			);
			fclose(sf);
		}
		{
			dm_row r;
			memset(&r, 0, sizeof r);
			r.snap_id = 13;
			r.family = 5;
			r.live = DM_PAGE;
			r.changed = 0xFFFF;
			for (int c = 0; c < DM_NPRED; c++) r.cost[c] = DM_PAGE + 4;
			r.cost[DM_P_ZERO] = 4;
			dm_buf b = {0};
			uint32_t h[4] = {0x31574f52u, DM_SCHEMA, sizeof(dm_row), 1};
			dm_buf_put(&b, "DMROWS01", 8);
			dm_buf_put(&b, h, sizeof h);
			dm_buf_put(&b, &r, sizeof r);
			snprintf(p, sizeof p, "%s/13.bin", d1);
			CHECK(dm_write_file(p, b.p, b.n, NULL) == DM_OK);
			dm_buf_free(&b);
		}
		for (int k = 0; k < 2; k++) {
			dm_row r;
			memset(&r, 0, sizeof r);
			r.snap_id = (uint32_t) (12 + 38 * k);
			r.family = 4;
			r.live = DM_PAGE;
			r.split = k ? 0 : 2;
			r.changed = 0xFFFF;
			for (int c = 0; c < DM_NPRED; c++) r.cost[c] = DM_PAGE + 4;
			r.cost[DM_P_ZERO] = 4;
			dm_buf b = {0};
			uint32_t h[4] = {0x31574f52u, DM_SCHEMA, sizeof(dm_row), 1};
			dm_buf_put(&b, "DMROWS01", 8);
			dm_buf_put(&b, h, sizeof h);
			dm_buf_put(&b, &r, sizeof r);
			snprintf(p, sizeof p, "%s/%u.bin", k ? vd : d1, r.snap_id);
			CHECK(dm_write_file(p, b.p, b.n, NULL) == DM_OK);
			dm_buf_free(&b);
		}
	}
	char out[800];
	snprintf(out, sizeof out, "%s/m13.json", root);
	dm_error err = {0};
	CHECK(dm_m13_analysis_run(keep, out, &err) == DM_OK);
	dm_buf js = {0};
	CHECK(dm_read_file(out, &js, 1 << 22, NULL) == DM_OK);
	cJSON* j = js.p ? cJSON_Parse((const char*) js.p) : NULL;
	CHECK(j != NULL);
	CHECK(cJSON_GetObjectItem(cJSON_GetObjectItem(j, "views"), "live_q3") == NULL);
	cJSON* live = cJSON_GetObjectItem(cJSON_GetObjectItem(j, "views"), "live_q3_corpus");
	CHECK(cJSON_GetObjectItem(live, "snapshots")->valuedouble == 2);
	CHECK(
		cJSON_IsString(cJSON_GetObjectItem(live, "population")) &&
		strstr(cJSON_GetObjectItem(live, "population")->valuestring, "corpus snapshots")
	);
	cJSON* ladp = cJSON_GetObjectItem(cJSON_GetObjectItem(j, "views"), "live_adapters");
	CHECK(cJSON_GetObjectItem(ladp, "snapshots")->valuedouble == 1);
	CHECK(cJSON_GetObjectItem(ladp, "rows")->valuedouble == 1);
	CHECK(cJSON_GetObjectItem(ladp, "families")->valuedouble == 1);
	cJSON* vv = cJSON_GetObjectItem(cJSON_GetObjectItem(j, "views"), "validation");
	CHECK(cJSON_GetObjectItem(vv, "snapshots")->valuedouble == 1);
	CHECK(cJSON_GetObjectItem(vv, "snapshots_without_stats")->valuedouble == 1);
	CHECK(cJSON_IsString(cJSON_GetObjectItem(vv, "reference_depth")));
	CHECK(cJSON_GetObjectItem(live, "snapshots_without_stats")->valuedouble == 0);
	cJSON* pol = cJSON_GetObjectItem(live, "policies");
	CHECK(cJSON_GetObjectItem(live, "rows")->valuedouble == 8);
	CHECK(cJSON_GetObjectItem(live, "rows_with_sidecar")->valuedouble == 8);
	// oracle_std_base: 4 + 100 + 1000 + 200 per snapshot
	cJSON* ob = cJSON_GetObjectItem(pol, "oracle_std_base");
	CHECK(fabs(cJSON_GetObjectItem(ob, "retained_bytes")->valuedouble - 2 * 1304) < 1e-9);
	// with the affine plan page 3 costs 12
	cJSON* os = cJSON_GetObjectItem(pol, "oracle_std");
	CHECK(fabs(cJSON_GetObjectItem(os, "retained_bytes")->valuedouble - 2 * 1116) < 1e-9);
	// oracle_std reads: page 1 seq after a zero page 2048, page 2 zstd 4096, page 3 direct 0
	CHECK(
		fabs(
			cJSON_GetObjectItem(os, "materialized_bytes_per_read")->valuedouble -
			(2048.0 + 4096.0) / 4
		) < 1e-6
	);
	// base has page 3 as w32 after the zstd page: 2048 + 4096
	CHECK(
		fabs(
			cJSON_GetObjectItem(ob, "materialized_bytes_per_read")->valuedouble -
			(2048.0 + 4096 + 2048 + 4096) / 4
		) < 1e-6
	);
	// direct_std: page 1 and 2 fall back to raw, page 3 affine
	cJSON* ds = cJSON_GetObjectItem(pol, "direct_std");
	CHECK(
		fabs(cJSON_GetObjectItem(ds, "retained_bytes")->valuedouble - 2 * (4 + 4100 + 4100 + 12)) <
		1e-9
	);
	CHECK(cJSON_GetObjectItem(ds, "materialized_bytes_per_read")->valuedouble == 0);
	// incremental: snapshot 11 page 1 is temporal on snapshot 10's page, which was w32
	// (materialized)
	cJSON* dep = cJSON_GetObjectItem(cJSON_GetObjectItem(live, "reference_depth"), "oracle_inc");
	CHECK(cJSON_GetArrayItem(cJSON_GetObjectItem(dep, "depth_1_to_8plus"), 0)->valuedouble == 1);
	CHECK(cJSON_GetObjectItem(dep, "reference_page_materialized")->valuedouble == 1);
	cJSON* da =
		cJSON_GetObjectItem(cJSON_GetObjectItem(live, "direct_access_predictors"), "affine");
	CHECK(cJSON_GetObjectItem(da, "wins_over_base_std")->valuedouble == 2);
	CHECK(cJSON_GetObjectItem(da, "bytes_saved")->valuedouble == 2 * 188);
	cJSON* mu = cJSON_GetObjectItem(live, "mutation_of_direct_pages");
	// snapshot 11's pages 0 and 3 had direct parents (zero, affine) and stayed so
	CHECK(cJSON_GetObjectItem(mu, "parent_page_direct_std")->valuedouble == 2);
	CHECK(cJSON_GetObjectItem(mu, "still_direct_std")->valuedouble == 2);
	cJSON_Delete(j);
	dm_buf_free(&js);
}

static void set_ctr(dm_mem* m, uint64_t off, uint64_t v) {
	uint8_t* p = dm_mem_page_rw(m, (uint32_t) (off / DM_PAGE));
	if (p) memcpy(p + off % DM_PAGE, &v, 8);
}

// a copy of a profile with its workload family renamed, or with the key spoiled when name is NULL
static char* rename_wf(const char* json, const char* name) {
	const char* key = "\"wfamily\":\"wf-test\"";
	const char* at = strstr(json, key);
	if (!at) return NULL;
	size_t head = (size_t) (at - json);
	char* cp = malloc(strlen(json) + 64);
	if (!cp) return NULL;
	memcpy(cp, json, head);
	int n = name ? snprintf(cp + head, 64, "\"wfamily\":\"%s\"", name)
				 : snprintf(cp + head, 64, "\"wfamilx\":\"wf-test\"");
	strcpy(cp + head + n, at + strlen(key));
	return cp;
}

// a synthetic counter memory over four pages: zero, affine (direct), noise (native), a noisy ramp
// that w32 codes best (materialized to read)
static void test_profile(void) {
	dm_mem m = {0}, cm = {0};
	CHECK(dm_mem_init(&m, 4 * DM_PAGE) == DM_OK);
	CHECK(dm_mem_init(&cm, 257 * 65536ull) == DM_OK);
	uint8_t *p1 = dm_mem_page_rw(&m, 1), *p2 = dm_mem_page_rw(&m, 2), *p3 = dm_mem_page_rw(&m, 3);
	if (!p1 || !p2 || !p3) return;
	for (int j = 0; j < 1024; j++) put_word(p1, j, 4, 64u + 16u * (uint32_t) j);
	for (int i = 0; i < DM_PAGE; i++) p2[i] = (uint8_t) rnd();
	for (int j = 0; j < 1024; j++) put_word(p3, j, 4, 3u * (uint32_t) j * 251u + (rnd() & 3));
	set_ctr(&cm, DM_INSTR_READS + 8 * 1, 100);
	set_ctr(&cm, DM_INSTR_READS + 8 * 3, 50);
	set_ctr(&cm, DM_INSTR_WRITES + 8 * 3, 10);
	set_ctr(&cm, DM_INSTR_SITES + 0, 100);
	set_ctr(&cm, DM_INSTR_SITES + 8, 50);
	set_ctr(&cm, DM_INSTR_SITES + 16, 10);
	dm_buf classes = {0};
	dm_m13_profile_in in = {
		.bin_id = 5,
		.family = 2,
		.wfamily = "wf-test",
		.input = "noargs",
		.fuel = 1 << 24,
		.mem0 = &m,
		.counters = &cm,
		.nsites = 3,
		.classes = &classes
	};
	dm_buf out = {0};
	dm_error err = {0};
	CHECK(dm_m13_profile(&in, &out, &err) == DM_OK);
	// the simulator's class table: 8 bytes a page; zero is implicit and direct at 4 bytes, the
	// affine page a direct self form, the noise page native-sized and not direct, the ramp seq_left
	CHECK(classes.n == 4 * 8);
	if (classes.n == 32) {
		const uint8_t* c = classes.p;
		uint32_t b0 = c[0] | c[1] << 8, b2 = c[16] | c[17] << 8;
		CHECK(b0 == 4 && c[4] == 1 && c[12] == 1 && c[20] == 0 && c[28] == 0 && b2 > 4000);
		for (int p = 0; p < 4; p++)
			CHECK(c[8 * p + 5] < DM_NPRED && c[8 * p + 6] == 0 && c[8 * p + 7] == 0);
	}
	dm_buf_free(&classes);
	cJSON* j = out.p ? cJSON_ParseWithLength((const char*) out.p, out.n) : NULL;
	CHECK(j != NULL);
	if (!j) return;
	CHECK(
		cJSON_IsString(cJSON_GetObjectItem(j, "wfamily")) &&
		!strcmp(cJSON_GetObjectItem(j, "wfamily")->valuestring, "wf-test")
	);
	CHECK(cJSON_GetObjectItem(j, "reads")->valuedouble == 150);
	CHECK(cJSON_GetObjectItem(j, "writes")->valuedouble == 10);
	CHECK(cJSON_GetObjectItem(j, "pages_touched")->valuedouble == 2);
	CHECK(cJSON_GetObjectItem(j, "pages_written")->valuedouble == 1);
	cJSON* hot = cJSON_GetObjectItem(j, "hot_pages");
	CHECK(
		cJSON_GetObjectItem(hot, "p50")->valuedouble == 1 &&
		cJSON_GetObjectItem(hot, "p90")->valuedouble == 2
	);
	cJSON* ac = cJSON_GetObjectItem(cJSON_GetObjectItem(j, "access_share_by_class"), "oracle_std");
	CHECK(fabs(cJSON_GetObjectItem(ac, "self")->valuedouble - 0.625) < 1e-9);
	CHECK(fabs(cJSON_GetObjectItem(ac, "seq_left")->valuedouble - 0.375) < 1e-9);
	// page 3 (w32, after the native page 2: nothing to materialize on the left) costs 2048 per read
	cJSON* ra = cJSON_GetObjectItem(j, "materialized_bytes_per_read_weighted");
	CHECK(fabs(cJSON_GetObjectItem(ra, "oracle_std")->valuedouble - 50.0 * 2048 / 150) < 1e-3);
	cJSON* ex = cJSON_GetObjectItem(j, "expansion");
	// touched pages that must be materialized go native (page 3); the affine page stays at 12 bytes
	CHECK(
		fabs(
			cJSON_GetObjectItem(ex, "touched_materialized_native")->valuedouble -
			round(16384.0 / (4 + 12 + 4100 + 4096) * 1000) / 1000
		) < 1e-9
	);
	CHECK(
		cJSON_GetObjectItem(ex, "touched_native")->valuedouble <
		cJSON_GetObjectItem(ex, "touched_materialized_native")->valuedouble
	);
	cJSON* si = cJSON_GetObjectItem(j, "sites");
	CHECK(cJSON_GetObjectItem(si, "executed")->valuedouble == 3);
	CHECK(
		cJSON_GetObjectItem(si, "p90")->valuedouble == 2 &&
		cJSON_GetObjectItem(si, "p99")->valuedouble == 3
	);
	cJSON_Delete(j);
	// the report folds the profile into family-weighted means
	char root[512], pd[700], pp[800], rep[800];
	make_root(root, sizeof root);
	snprintf(pd, sizeof pd, "%s/keep/m13/profile", root);
	snprintf(pp, sizeof pp, "%s/5.json", pd);
	snprintf(rep, sizeof rep, "%s/m13.json", root);
	CHECK(dm_mkdir_p(pd, NULL) == DM_OK && dm_write_file(pp, out.p, out.n, NULL) == DM_OK);
	// an adapter workload's profile is named by its adapter, not its binary, and counts apart
	char* ad = strndup((const char*) out.p, out.n);
	char* at = ad ? strstr(ad, "\"noargs\"") : NULL;
	char* fa = ad ? strstr(ad, "\"family\":2") : NULL;
	CHECK(at && fa);
	if (at && fa) {
		memcpy(at, "\"adapt:\"", 8);
		fa[9] = '7';
		// two workload families on one binary family, one family with two profiles, and an older
		// profile that names none
		static const char* const wfn[4] = {"wa", "wa", "wb", NULL};
		static const char* const names[4] = {"adapt-x-s", "adapt-x-l", "adapt-y-s", "adapt-z-s"};
		for (int k = 0; k < 4; k++) {
			char* cp = rename_wf(ad, wfn[k]);
			CHECK(cp != NULL);
			if (!cp) continue;
			snprintf(pp, sizeof pp, "%s/%s.json", pd, names[k]);
			CHECK(dm_write_file(pp, cp, strlen(cp), NULL) == DM_OK);
			free(cp);
		}
	}
	free(ad);
	// item 6 frontier: two version-2 simulations and one version-1 file that is left out
	char sd[900], sp[1000];
	snprintf(sd, sizeof sd, "%s/keep/m13/sim", root);
	CHECK(dm_mkdir_p(sd, NULL) == DM_OK);
	static const char* const sims[3] = {
		"{\"version\":2,\"policies\":["
		"{\"policy\":\"lru\",\"direct\":false,\"write_native\":false,\"frame_fraction\":\"4/64\","
		"\"expansion\":3,\"overhead\":0.1,\"overhead_upper\":5},"
		"{\"policy\":\"lru\",\"direct\":false,\"write_native\":false,\"frame_fraction\":\"16/64\","
		"\"expansion\":2,\"overhead\":0.05,\"overhead_upper\":3},"
		"{\"policy\":\"lfu\",\"direct\":false,\"write_native\":false,\"frame_fraction\":\"4/64\","
		"\"expansion\":1,\"overhead\":0.2,\"overhead_upper\":6}]}",
		"{\"version\":2,\"policies\":["
		"{\"policy\":\"lru\",\"direct\":false,\"write_native\":false,\"frame_fraction\":\"4/64\","
		"\"expansion\":5,\"overhead\":0.3,\"overhead_upper\":7},"
		"{\"policy\":\"lru\",\"direct\":false,\"write_native\":false,\"frame_fraction\":\"16/64\","
		"\"expansion\":2,\"overhead\":0.05,\"overhead_upper\":3},"
		"{\"policy\":\"lfu\",\"direct\":false,\"write_native\":false,\"frame_fraction\":\"4/64\","
		"\"expansion\":1,\"overhead\":0.2,\"overhead_upper\":6}]}",
		"{\"version\":1,\"policies\":[{\"policy\":\"lru\",\"frame_fraction\":\"1/64\","
		"\"expansion\":99,\"overhead\":0,\"overhead_upper\":0}]}"
	};
	for (int i = 0; i < 3; i++) {
		snprintf(sp, sizeof sp, "%s/%d.json", sd, i + 1);
		CHECK(dm_write_file(sp, sims[i], strlen(sims[i]), NULL) == DM_OK);
	}
	snprintf(pd, sizeof pd, "%s/keep", root);
	CHECK(dm_m13_analysis_run(pd, rep, &err) == DM_OK);
	dm_buf js = {0};
	CHECK(dm_read_file(rep, &js, 1 << 22, NULL) == DM_OK);
	j = js.p ? cJSON_ParseWithLength((const char*) js.p, js.n) : NULL;
	// lab: every planted page with up to 20 noise bytes is recovered, and noise and PRNG pages
	// never yield a usable plan (heavy noise and the 60% page are measured, not asserted)
	cJSON* lab = j ? cJSON_GetObjectItem(j, "lab") : NULL;
	cJSON* it;
	int lab_ok = lab != NULL;
	cJSON_ArrayForEach(it, cJSON_GetObjectItem(lab, "planted")) {
		if (cJSON_GetObjectItem(it, "noise_bytes")->valuedouble <= 20)
			lab_ok &= cJSON_GetObjectItem(it, "recovered")->valuedouble == 32;
	}
	cJSON_ArrayForEach(it, cJSON_GetObjectItem(lab, "adversarial")) {
		const char* cs = cJSON_GetObjectItem(it, "case")->valuestring;
		if (strcmp(cs, "affine_60pct_replaced"))
			lab_ok &= cJSON_GetObjectItem(it, "usable_plans")->valuedouble == 0;
	}
	CHECK(lab_ok);
	cJSON* ap = j ? cJSON_GetObjectItem(j, "access_profiles") : NULL;
	CHECK(ap && cJSON_GetObjectItem(ap, "binaries") == NULL);
	CHECK(ap && cJSON_GetObjectItem(ap, "profiles")->valuedouble == 5);
	CHECK(ap && cJSON_GetObjectItem(ap, "families")->valuedouble == 2);
	cJSON* fw = ap ? cJSON_GetObjectItem(
						 cJSON_GetObjectItem(ap, "family_weighted"), "access_on_direct_oracle"
					 )
				   : NULL;
	CHECK(fw && fabs(cJSON_GetObjectItem(fw, "mean")->valuedouble - 0.625) < 1e-9);
	CHECK(fw && fabs(cJSON_GetObjectItem(fw, "median")->valuedouble - 0.625) < 1e-9);
	cJSON *apc = ap ? cJSON_GetObjectItem(ap, "corpus") : NULL,
		  *apa = ap ? cJSON_GetObjectItem(ap, "adapters") : NULL;
	CHECK(apc && cJSON_GetObjectItem(apc, "profiles")->valuedouble == 1);
	CHECK(apc && !strcmp(cJSON_GetObjectItem(apc, "family_unit")->valuestring, "binary family"));
	// four adapter profiles on binary family 7: workload families wa (two profiles), wb, and the
	// older profile with no workload family, which falls back to its binary family
	CHECK(
		apa && cJSON_GetObjectItem(apa, "profiles")->valuedouble == 4 &&
		cJSON_GetObjectItem(apa, "families")->valuedouble == 3
	);
	CHECK(apa && !strcmp(cJSON_GetObjectItem(apa, "family_unit")->valuestring, "workload family"));
	CHECK(apa && cJSON_GetObjectItem(apa, "profiles_without_workload_family")->valuedouble == 1);
	cJSON* rt =
		apa ? cJSON_GetObjectItem(
				  cJSON_GetObjectItem(apa, "family_weighted"), "touched_direct_over_touched_native"
			  )
			: NULL;
	CHECK(
		rt && cJSON_IsNumber(cJSON_GetObjectItem(rt, "median")) &&
		cJSON_GetObjectItem(rt, "median")->valuedouble >= 1
	);
	cJSON* fr = j ? cJSON_GetObjectItem(j, "frontier") : NULL;
	CHECK(fr && cJSON_GetObjectItem(fr, "workloads")->valuedouble == 2);
	int seen = 0;
	cJSON_ArrayForEach(it, cJSON_GetObjectItem(fr, "points")) {
		const char* pol = cJSON_GetObjectItem(it, "policy")->valuestring;
		const char* ff = cJSON_GetObjectItem(it, "frame_fraction")->valuestring;
		double ex = cJSON_GetObjectItem(it, "expansion_median")->valuedouble;
		double ov = cJSON_GetObjectItem(it, "overhead_median")->valuedouble;
		int on = cJSON_IsTrue(cJSON_GetObjectItem(it, "frontier"));
		if (!strcmp(pol, "lru") && !strcmp(ff, "4/64"))
			seen += ex == 4 && fabs(ov - 0.2) < 1e-9 && on &&
					cJSON_GetObjectItem(it, "overhead_upper_median")->valuedouble == 6;
		if (!strcmp(pol, "lru") && !strcmp(ff, "16/64")) seen += ex == 2 && on;
		if (!strcmp(pol, "lfu")) seen += ex == 1 && !on;
		if (!strcmp(ff, "1/64")) seen -= 10;
	}
	CHECK(seen == 3);
	cJSON_Delete(j);
	dm_buf_free(&js);
	dm_buf_free(&out);
	dm_mem_free(&m);
	dm_mem_free(&cm);
}

int main(void) {
	test_planted();
	test_adversarial();
	test_liveness();
	test_malformed();
	test_exact_get();
	test_snapshot();
	test_report();
	test_profile();
	return t_done("test_m13");
}
