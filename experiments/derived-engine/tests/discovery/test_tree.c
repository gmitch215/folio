#include "../../src/core/util.h"
#include "../../src/discovery/analysis.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

static uint64_t rs = 0x2545f4914f6cdd1dull;

static double unif(void) {
	rs ^= rs << 13;
	rs ^= rs >> 7;
	rs ^= rs << 17;
	return (double) (rs >> 11) * (1.0 / 9007199254740992.0);
}

static uint32_t next_cost(void) {
	return 1 + (uint32_t) (unif() * 4100);
}

static const uint32_t ALL = (1u << DM_NPRED) - 1u;

// a feature with five values separates ZERO (0, 0.25) from STRIDE1 (0.5 and up): one split, no
// regret
static void test_one_split(void) {
	enum
	{
		N = 400
	};
	dm_tsample* s = calloc(N, sizeof *s);
	for (uint32_t i = 0; i < N; i++) {
		s[i].family = i;
		s[i].feat[0] = (float) (i % 5) * 0.25f;
		for (int k = 1; k < DM_NFEAT; k++) s[i].feat[k] = (float) unif();
		for (int p = 0; p < DM_NPRED; p++) s[i].cost[p] = 1000;
		s[i].cost[s[i].feat[0] < 0.5f ? DM_P_ZERO : DM_P_STRIDE1] = 10;
	}
	dm_tree t;
	dm_error e = {0};
	CHECK(dm_tree_train(s, N, NULL, N, ALL, 7, 40, &t, &e) == DM_OK);
	CHECK(t.n == 3);
	CHECK(t.nodes[0].feat == 0);
	double regret = 0;
	for (uint32_t i = 0; i < N; i++) regret += s[i].cost[dm_tree_predict(&t, s[i].feat)] - 10;
	CHECK(regret == 0);
	dm_tree_free(&t);
	free(s);
}

// random costs with a depth cap of 7: at most 255 nodes, labels stay inside the allowed mask
static void test_caps_and_mask(void) {
	enum
	{
		N = 3000
	};
	dm_tsample* s = calloc(N, sizeof *s);
	for (uint32_t i = 0; i < N; i++) {
		for (int k = 0; k < DM_NFEAT; k++) s[i].feat[k] = (float) unif();
		for (int p = 0; p < DM_NPRED; p++) s[i].cost[p] = (uint16_t) (next_cost());
	}
	uint32_t mask = (1u << DM_P_ZERO) | (1u << DM_P_STRIDE1) | (1u << DM_P_RAW);
	dm_tree t;
	dm_error e = {0};
	CHECK(dm_tree_train(s, N, NULL, N, mask, 7, 40, &t, &e) == DM_OK);
	CHECK(t.n <= 255 && t.n > 1);
	int inside = 1;
	for (size_t i = 0; i < t.n; i++)
		if (t.nodes[i].feat < 0 && !(mask >> t.nodes[i].label & 1)) inside = 0;
	CHECK(inside);
	dm_tree_free(&t);
	free(s);
}

static void test_round_trip(void) {
	enum
	{
		N = 1500
	};
	dm_tsample* s = calloc(N, sizeof *s);
	for (uint32_t i = 0; i < N; i++) {
		for (int k = 0; k < DM_NFEAT; k++) s[i].feat[k] = (float) unif();
		for (int p = 0; p < DM_NPRED; p++) s[i].cost[p] = (uint16_t) next_cost();
	}
	dm_tree t, r;
	dm_error e = {0};
	CHECK(dm_tree_train(s, N, NULL, N, ALL, 7, 40, &t, &e) == DM_OK);
	dm_buf b = {0};
	CHECK(dm_tree_write(&t, &b) == DM_OK);
	const char* rest = NULL;
	CHECK(dm_tree_read((const char*) b.p, &r, &rest, &e) == DM_OK);
	CHECK(r.n == t.n && rest && *rest == 0);
	int same = 1;
	for (int i = 0; i < 1000; i++) {
		float f[DM_NFEAT];
		for (int k = 0; k < DM_NFEAT; k++) f[k] = (float) unif();
		if (dm_tree_predict(&t, f) != dm_tree_predict(&r, f)) same = 0;
	}
	CHECK(same);
	const char* bad = "dmtree 1 2\n0 0.5 1 2 0\n-1 0 -1 -1 3\n";
	dm_tree broken;
	CHECK(dm_tree_read(bad, &broken, &rest, &e) == DM_EINVAL);
	dm_tree_free(&r);
	dm_tree_free(&t);
	dm_buf_free(&b);
	free(s);
}

// the exported C function must agree with the in-memory tree on 10,000 rows
static void test_c_export(void) {
	enum
	{
		N = 2000,
		ROWS = 10000
	};
	dm_tsample* s = calloc(N, sizeof *s);
	for (uint32_t i = 0; i < N; i++) {
		for (int k = 0; k < DM_NFEAT; k++) s[i].feat[k] = (float) unif();
		for (int p = 0; p < DM_NPRED; p++) s[i].cost[p] = (uint16_t) next_cost();
	}
	dm_tree t;
	dm_error e = {0};
	CHECK(dm_tree_train(s, N, NULL, N, ALL, 7, 40, &t, &e) == DM_OK);

	char dir[256];
	snprintf(dir, sizeof dir, "/tmp/dm-tree-test-%d", (int) getpid());
	CHECK(dm_mkdir_p(dir, &e) == DM_OK);
	char path[300];
	dm_buf c = {0}, ts = {0};
	CHECK(dm_tree_emit_c(&t, "dm_select_predictor", &c) == DM_OK);
	CHECK(dm_tree_emit_ts(&t, "selectPredictor", &ts) == DM_OK);
	CHECK(strstr((const char*) ts.p, "export function selectPredictor(") != NULL);

	snprintf(path, sizeof path, "%s/sel.c", dir);
	CHECK(dm_write_file(path, c.p, c.n, &e) == DM_OK);
	snprintf(path, sizeof path, "%s/h.c", dir);
	FILE* h = fopen(path, "w");
	CHECK(h != NULL);
	if (h) {
		fprintf(
			h,
			"#include \"sel.c\"\n#include <stdio.h>\nint main(int argc, char **argv)\n{\n"
			"\tFILE *fi = fopen(argv[1], \"rb\");\n\tFILE *fo = fopen(argv[2], \"w\");\n"
			"\tfloat f[%d];\n\twhile (fi && fread(f, sizeof f, 1, fi) == 1)\n"
			"\t\tfprintf(fo, \"%%d\\n\", dm_select_predictor(f));\n\treturn 0;\n}\n",
			DM_NFEAT
		);
		fclose(h);
	}
	float* feats = malloc((size_t) ROWS * DM_NFEAT * sizeof *feats);
	int* want = malloc(ROWS * sizeof *want);
	for (int i = 0; i < ROWS; i++) {
		for (int k = 0; k < DM_NFEAT; k++) feats[i * DM_NFEAT + k] = (float) unif();
		want[i] = dm_tree_predict(&t, feats + i * DM_NFEAT);
	}
	snprintf(path, sizeof path, "%s/feat.bin", dir);
	CHECK(dm_write_file(path, feats, (size_t) ROWS * DM_NFEAT * sizeof *feats, &e) == DM_OK);
	char cmd[1600];
	snprintf(
		cmd, sizeof cmd, "cc -std=c17 -O1 -o %s/h %s/h.c && %s/h %s/feat.bin %s/pred.txt", dir, dir,
		dir, dir, dir
	);
	CHECK(system(cmd) == 0);
	snprintf(path, sizeof path, "%s/pred.txt", dir);
	FILE* p = fopen(path, "r");
	int mism = 0, got = 0;
	for (int i = 0; p && i < ROWS; i++) {
		int v = -1;
		if (fscanf(p, "%d", &v) != 1) break;
		got++;
		if (v != want[i]) mism++;
	}
	if (p) fclose(p);
	CHECK(got == ROWS);
	CHECK(mism == 0);
	fprintf(stderr, "c export: %d rows, %d mismatches, %zu nodes\n", got, mism, t.n);

	dm_tree_free(&t);
	dm_buf_free(&c);
	dm_buf_free(&ts);
	free(feats);
	free(want);
	free(s);
}

int main(void) {
	test_one_split();
	test_caps_and_mask();
	test_round_trip();
	test_c_export();
	fprintf(stderr, "test_tree: %d checks, %d failed\n", checks, fails);
	return fails ? 1 : 0;
}
