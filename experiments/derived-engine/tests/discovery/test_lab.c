#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../vendor/cjson/cJSON.h"
#include "lab.h"

static int t_n, t_f;

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		t_n++;                                                                                     \
		if (!(c)) {                                                                                \
			t_f++;                                                                                 \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
		}                                                                                          \
	} while (0)

static dm_sample* S;

static void test_generators(void) {
	dm_error e;
	dm_sample *a = calloc(1, sizeof *a), *b = calloc(1, sizeof *b);
	for (int arch = 0; arch < LAB_NARCH; arch++) {
		dm_lab_truth t;
		CHECK(dm_lab_gen(arch, 7, 3, a, &t) == DM_OK);
		CHECK(dm_lab_gen(arch, 7, 3, b, NULL) == DM_OK);
		CHECK(memcmp(a, b, sizeof *a) == 0);
		dm_lab_gen(arch, 8, 3, b, NULL);
		CHECK(arch == LAB_AFFINE || memcmp(a->cur, b->cur, DM_PAGE) != 0 || arch == LAB_RECORDS);
		CHECK(a->page % 8 != 0 && a->family == (uint32_t) arch * 8 + 3);
		CHECK(a->best_cost >= 1 && a->best_cost <= 4100);
		CHECK(strcmp(t.name, dm_lab_name(arch)) == 0);
		if (t.program[0]) {
			dm_dsl p;
			CHECK(dm_dsl_parse(t.program, &p, &e) == DM_OK);
		}
		CHECK(
			a->has_parent == (arch == LAB_RELOC || arch == LAB_MUTGRAPH || arch == LAB_P_PARADD ||
							  arch == LAB_P_PARGRAD || arch == LAB_P_MODPAR)
		);
		CHECK(a->has_module == (arch == LAB_P_MODPAR));
	}
	CHECK(dm_lab_gen(LAB_NARCH, 1, 0, a, NULL) != DM_OK);
	free(a);
	free(b);
}

// the planted program must be the data's real structure: cheaper than every base predictor
static void test_planted(void) {
	dm_error e;
	for (int k = 0; k < LAB_NPLANTED; k++) {
		int arch = LAB_FIRST_PLANTED + k, cheaper = 0, above = 0, n = 40;
		double base = 0, plant = 0;
		char text[160];
		dm_dsl p;
		CHECK(dm_lab_planted_text(arch, 5, text, sizeof text) == DM_OK);
		CHECK(dm_dsl_parse(text, &p, &e) == DM_OK);
		for (int i = 0; i < n; i++) {
			dm_lab_gen(arch, 5, (uint32_t) i, S, NULL);
			int pc = dm_dsl_bytes(dm_dsl_ref_bits(&p, S));
			cheaper += pc * 10 < S->best_cost * 6;
			above += S->best_cost > 2048;
			base += S->best_cost;
			plant += pc;
		}
		printf(
			"  %-14s base %.0f B, planted %.0f B per page; %d/%d below 60%% of base, %d/%d above "
			"the 2048 threshold\n",
			dm_lab_name(arch), base / n, plant / n, cheaper, n, above, n
		);
		CHECK(cheaper >= n * 9 / 10);
		CHECK(above >= n * 8 / 10);
	}
	char a[160], b[160];
	dm_lab_planted_text(LAB_P_PARADD, 1, a, sizeof a);
	dm_lab_planted_text(LAB_P_PARADD, 2, b, sizeof b);
	CHECK(strcmp(a, b) != 0);
}

static void test_pool_rules(void) {
	// the base cost matches the codec on a hand-built page: zero is 4 bytes
	memset(S, 0, sizeof *S);
	S->page = 1;
	int bp;
	CHECK(dm_lab_base_cost(S, &bp) == 4 && bp == DM_P_ZERO);
	// noise: neither the catalog nor zstd-1 codes it cheaply
	uint64_t z = 88172645463325252ull;
	for (int i = 0; i < DM_PAGE; i++) {
		z ^= z << 13, z ^= z >> 7, z ^= z << 17;
		S->cur[i] = (uint8_t) z;
	}
	CHECK(dm_lab_base_cost(S, &bp) > 2048);
	// a repeating ramp: zstd-1 is the incumbent
	for (int i = 0; i < DM_PAGE; i++) S->cur[i] = (uint8_t) i;
	CHECK(dm_lab_base_cost(S, &bp) < 600 && bp == DM_P_ZSTD1);
}

static void test_smoke_run(const char* dir) {
	dm_lab_cfg c;
	dm_lab_cfg_defaults(&c);
	c.dir = dir;
	c.per_arch = 40;
	c.duration_s = 4;
	c.check_every_s = 1;
	c.use_gpu = 0;
	c.nthreads = 4;
	c.search.beam = 256;
	c.search.children = 256;
	c.search.enum_max = 3;
	c.search.lag_start = 8;
	c.search.widths = 5;
	dm_lab_report r;
	dm_error e;
	CHECK(dm_lab_run(&c, &r, &e) == DM_OK);
	CHECK(r.ntrain > 100 && r.nval > 20 && r.evaluated > 0 && r.page_evals > 0);
	for (int a = 0; a < LAB_NARCH; a++) CHECK(r.kept[a] <= 40 && r.attempts[a] >= r.kept[a]);
	for (int k = 0; k < LAB_NPLANTED; k++) {
		CHECK(r.op[k].planted_bytes > 0 && r.op[k].nval > 0);
		CHECK(r.op[k].status >= 0 && r.op[k].status <= 2);
		CHECK((r.op[k].status == 0) == (r.op[k].better_s < 0));
	}
	dm_lab_report_print(&r, stdout);
}

static int stop_now(void* u) {
	(*(int*) u)++;
	return 0;
}

// the daemon's stop hook ends the search at once and marks the run; the M12 record carries every
// planted operator with its status, and missing times as null
static void test_go_and_json(void) {
	char dir[] = "/tmp/dm-lab-go-XXXXXX";
	CHECK(mkdtemp(dir) != NULL);
	dm_lab_cfg c;
	dm_lab_cfg_defaults(&c);
	c.dir = dir;
	c.per_arch = 8;
	c.duration_s = 30;
	c.use_gpu = 0;
	c.nthreads = 1;
	int calls = 0;
	c.go = stop_now;
	c.go_u = &calls;
	dm_lab_report r;
	dm_error e;
	CHECK(dm_lab_run(&c, &r, &e) == DM_OK);
	CHECK(r.interrupted == 1 && calls == 1 && r.elapsed_s < 5);
	r.op[0].status = 2;
	r.op[0].recovered_s = 11;
	r.op[0].better_s = 11;
	r.op[1].status = 1;
	r.op[1].better_s = 40;
	char* js = dm_lab_report_json(&r, 3, 1795800000);
	cJSON* j = js ? cJSON_Parse(js) : NULL;
	CHECK(j && cJSON_GetObjectItem(j, "seed")->valuedouble == 3);
	cJSON* ops = j ? cJSON_GetObjectItem(j, "operators") : NULL;
	CHECK(cJSON_GetArraySize(ops) == LAB_NPLANTED);
	cJSON *o0 = cJSON_GetArrayItem(ops, 0), *o1 = cJSON_GetArrayItem(ops, 1),
		  *o2 = cJSON_GetArrayItem(ops, 2);
	CHECK(o0 && !strcmp(cJSON_GetObjectItem(o0, "status")->valuestring, "recovered"));
	CHECK(
		o1 && !strcmp(cJSON_GetObjectItem(o1, "status")->valuestring, "matched") &&
		cJSON_IsNull(cJSON_GetObjectItem(o1, "recovered_s"))
	);
	CHECK(
		o2 && !strcmp(cJSON_GetObjectItem(o2, "status")->valuestring, "missed") &&
		cJSON_IsNull(cJSON_GetObjectItem(o2, "matched_s"))
	);
	CHECK(
		o0 && cJSON_IsString(cJSON_GetObjectItem(o0, "planted")) &&
		strlen(cJSON_GetObjectItem(o0, "planted")->valuestring) > 0
	);
	cJSON_Delete(j);
	free(js);
}

int main(int argc, char** argv) {
	S = calloc(1, sizeof *S);
	if (argc > 3 && strcmp(argv[1], "run") == 0) {
		// test_lab run <dir> <seconds> [gpu 0|1] [per_arch] [threads] [seed]
		dm_lab_cfg c;
		dm_lab_cfg_defaults(&c);
		c.dir = argv[2];
		c.duration_s = atof(argv[3]);
		c.use_gpu = argc > 4 ? atoi(argv[4]) : 1;
		if (argc > 5) c.per_arch = atoi(argv[5]);
		if (argc > 6) c.nthreads = atoi(argv[6]);
		if (argc > 7) c.seed = strtoull(argv[7], NULL, 10);
		c.verbose = 1;
		dm_lab_report r;
		dm_error e;
		int rc = dm_lab_run(&c, &r, &e);
		if (rc) fprintf(stderr, "lab failed: %s\n", e.msg);
		dm_lab_report_print(&r, stdout);
		return rc ? 1 : 0;
	}
	test_generators();
	test_planted();
	test_pool_rules();
	test_go_and_json();
	if (argc > 2 && strcmp(argv[1], "smoke") == 0) test_smoke_run(argv[2]);
	printf("test_lab: %d checks, %d failed\n", t_n, t_f);
	return t_f ? 1 : 0;
}
